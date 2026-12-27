// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileManager.cpp
 * @brief Implements bounded tile scheduling, cache lookup, and cancellation.
 */
#include "mapwingis/tiles/TileManager.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <exception>
#include <limits>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <windows.h>

#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"

namespace mwg
{
    namespace
    {
        constexpr std::size_t kMaximumFailureRecords = 4096;

        void ReportDiagnosticFailure(const std::string_view message) noexcept
        {
            try
            {
                GdalEnvironment::ReportDiagnostic(LogLevel::Warning, message);
            }
            catch (...)
            {
                ::OutputDebugStringA(
                    "The GDAL diagnostic handler also failed.\n");
            }
        }

        struct TileKeyHash
        {
            [[nodiscard]] std::size_t operator()(const TileKey& key) const noexcept
            {
                std::size_t hash = std::hash<std::string>{}(key.providerId);
                const auto combine = [&hash](const std::size_t value)
                {
                    hash ^= value + 0x9e3779b9 + (hash << 6) + (hash >> 2);
                };
                combine(std::hash<int>{}(key.coordinate.matrixLevel));
                combine(std::hash<std::int64_t>{}(key.coordinate.column));
                combine(std::hash<std::int64_t>{}(key.coordinate.row));
                return hash;
            }
        };

        [[nodiscard]] std::int64_t UnixNow() noexcept
        {
            return std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
        }
    }

    class TileManager::Impl
    {
        struct QueueItem
        {
            TileKey key;
            double priority = 0.0;
            std::uint64_t generation = 0;
            std::uint64_t sequence = 0;

            [[nodiscard]] bool operator<(const QueueItem& other) const noexcept
            {
                if (priority != other.priority)
                    return priority > other.priority;
                if (sequence != other.sequence)
                    return sequence > other.sequence;
                if (key.coordinate.row != other.key.coordinate.row)
                    return key.coordinate.row > other.key.coordinate.row;
                if (key.coordinate.column != other.key.coordinate.column)
                    return key.coordinate.column > other.key.coordinate.column;
                return false;
            }
        };

        struct Pending
        {
            std::vector<TileManager::Callback> callbacks;
            std::uint64_t generation = 0;
            std::uint64_t sequence = 0;
            double priority = 0.0;
        };

        class State
        {
        public:
            State(
                TileProvider providerValue,
                TileManagerOptions optionsValue,
                std::shared_ptr<TileHttpClient> httpClient)
                : provider(std::move(providerValue)),
                  options(std::move(optionsValue)),
                  source(
                      provider,
                      httpClient ? std::move(httpClient) :
                                   std::make_shared<WinHttpTileClient>(),
                      options.diagnosticCallback),
                  memoryCache(
                      options.memoryCache
                          ? options.memoryCache
                          : std::make_shared<TileMemoryCache>(
                                options.memoryCacheBytes))
            {
                if (options.workerCount == 0)
                    throw InvalidArgument("Tile manager requires at least one worker");
                if (options.failedRequestRetrySeconds < 0)
                    throw InvalidArgument("Tile failure retry interval cannot be negative");
            }

            void Start(const std::shared_ptr<State>& owner)
            {
                workers.reserve(options.workerCount);
                try
                {
                    for (std::size_t index = 0; index < options.workerCount; ++index)
                    {
                        workers.emplace_back(
                            [owner] { owner->WorkerLoop(); });
                    }
                }
                catch (...)
                {
                    Stop();
                    throw;
                }
            }

            void Stop() noexcept
            {
                bool onWorker = false;
                {
                    const std::lock_guard lock(mutex);
                    stopping = true;
                    queue = {};
                    pending.clear();
                    for (const auto& [key, active] : activeCancellations)
                    {
                        (void)key;
                        active->Cancel();
                    }
                    const auto current = std::this_thread::get_id();
                    onWorker = std::any_of(
                        workers.begin(), workers.end(),
                        [current](const std::thread& worker)
                        {
                            return worker.get_id() == current;
                        });
                }
                condition.notify_all();

                for (std::thread& worker : workers)
                {
                    if (!worker.joinable())
                        continue;
                    try
                    {
                        if (onWorker)
                            worker.detach();
                        else
                            worker.join();
                    }
                    catch (const std::system_error&)
                    {
                    }
                }
            }

            void RequestTiles(
                const std::span<const TileRequest> requests,
                TileManager::Callback callback)
            {
                bool accepted = false;
                {
                    const std::lock_guard lock(mutex);
                    if (stopping)
                        throw CoreError("Tile manager is stopping");

                    for (const TileRequest& request : requests)
                    {
                        const TileKey key{
                            std::string(provider.Id()), request.coordinate};
                        const auto existing = pending.find(key);
                        if (existing != pending.end() &&
                            existing->second.generation == generation)
                        {
                            existing->second.callbacks.push_back(callback);
                            if (activeCancellations.find(key) ==
                                    activeCancellations.end() &&
                                request.priority < existing->second.priority)
                            {
                                existing->second.priority = request.priority;
                                existing->second.sequence = NextSequence();
                                queue.push(
                                    {key, request.priority, generation,
                                     existing->second.sequence});
                                accepted = true;
                            }
                            continue;
                        }

                        const auto requestSequence = NextSequence();
                        pending[key] = {
                            {callback}, generation, requestSequence, request.priority};
                        queue.push(
                            {key, request.priority, generation, requestSequence});
                        accepted = true;
                    }
                }
                if (accepted)
                    condition.notify_all();
            }

            void RequestVisibleTiles(
                const int matrixLevel, const Extent& extent,
                TileManager::Callback callback)
            {
                const std::vector<TileCoordinate> coordinates =
                    provider.VisibleCoordinates(matrixLevel, extent);
                std::vector<TileRequest> requests;
                requests.reserve(coordinates.size());
                const double centerX = extent.CenterX();
                const double centerY = extent.CenterY();
                for (const TileCoordinate& coordinate : coordinates)
                {
                    const auto tileExtent = provider.TileExtent(coordinate);
                    if (!tileExtent)
                        throw CoreError("Visible tile coordinate has no extent");
                    const double deltaX = tileExtent->CenterX() - centerX;
                    const double deltaY = tileExtent->CenterY() - centerY;
                    requests.push_back(
                        {coordinate, deltaX * deltaX + deltaY * deltaY});
                }
                RequestTiles(requests, std::move(callback));
            }

            void CancelAll() noexcept
            {
                const std::lock_guard dispatchLock(dispatchMutex);
                {
                    const std::lock_guard lock(mutex);
                    ++generation;
                    queue = {};
                    pending.clear();
                    for (const auto& [key, active] : activeCancellations)
                    {
                        (void)key;
                        active->Cancel();
                    }
                }
                condition.notify_all();
            }

            void CancelTiles(const std::span<const TileKey> keys)
            {
                if (keys.empty())
                {
                    return;
                }
                std::unordered_set<TileKey, TileKeyHash> cancelled(
                    keys.begin(), keys.end());
                {
                    const std::lock_guard lock(mutex);
                    for (const TileKey& key : cancelled)
                    {
                        pending.erase(key);
                        const auto [first, last] =
                            activeCancellations.equal_range(key);
                        for (auto active = first; active != last; ++active)
                        {
                            active->second->Cancel();
                        }
                    }
                    std::priority_queue<QueueItem> retained;
                    while (!queue.empty())
                    {
                        QueueItem item = queue.top();
                        queue.pop();
                        if (cancelled.find(item.key) == cancelled.end())
                        {
                            retained.push(std::move(item));
                        }
                    }
                    queue = std::move(retained);
                }
                condition.notify_all();
            }

            void ClearCache()
            {
                CancelAll();
                const std::unique_lock commitLock(cacheCommitMutex);
                memoryCache->Clear();
                std::shared_ptr<TileDiskCache> cache;
                {
                    const std::lock_guard cacheLock(cacheMutex);
                    diskCacheUnavailable = false;
                    cache = EnsureDiskCache();
                }
                if (cache)
                    cache->Clear();
            }

            [[nodiscard]] std::size_t PendingCount() const noexcept
            {
                const std::lock_guard lock(mutex);
                return pending.size();
            }

            void RethrowCallbackException() const
            {
                const std::lock_guard lock(mutex);
                if (callbackException)
                    std::rethrow_exception(callbackException);
            }

        private:
            [[nodiscard]] std::shared_ptr<TileDiskCache> EnsureDiskCache()
            {
                if (diskCache == nullptr && !options.diskCachePath.empty())
                {
                    diskCache = std::make_shared<TileDiskCache>(
                        options.diskCachePath, options.diskCacheBytes);
                }
                return diskCache;
            }

            [[nodiscard]] std::string DisableDiskCache(
                const std::shared_ptr<TileDiskCache>& cache,
                const std::exception& error) noexcept
            {
                {
                    const std::lock_guard cacheLock(cacheMutex);
                    if (diskCache != cache)
                    {
                        return {};
                    }
                    diskCache.reset();
                    diskCacheUnavailable = true;
                }
                try
                {
                    return std::string(
                               "Background tile disk cache is unavailable; "
                               "continuing without persistent caching: ") +
                           error.what();
                }
                catch (...)
                {
                    ReportDiagnosticFailure(
                        "Could not format the tile disk-cache diagnostic");
                    return {};
                }
            }

            void ReportDiskCacheDiagnostic(
                const std::string_view message) const noexcept
            {
                if (message.empty())
                {
                    return;
                }
                try
                {
                    ReportDiagnostic(message);
                    GdalEnvironment::ReportDiagnostic(
                        LogLevel::Warning, message);
                }
                catch (...)
                {
                    ReportDiagnosticFailure(
                        "Tile disk-cache diagnostic reporting failed");
                }
            }

            void ReportDiagnostic(const std::string_view message) const noexcept
            {
                if (!options.diagnosticCallback || message.empty())
                    return;
                try
                {
                    options.diagnosticCallback(message);
                }
                catch (const std::exception& error)
                {
                    ReportDiagnosticFailure(error.what());
                }
                catch (...)
                {
                    ReportDiagnosticFailure(
                        "Tile diagnostic callback threw a non-standard exception");
                }
            }

            void ReportRequestResult(const TileRequestResult& result) const noexcept
            {
                try
                {
                    const TileCoordinate& coordinate = result.key.coordinate;
                    std::string message =
                        "Tile z=" + std::to_string(coordinate.matrixLevel) +
                        " x=" + std::to_string(coordinate.column) +
                        " y=" + std::to_string(coordinate.row) + ": ";
                    switch (result.state)
                    {
                        case TileRequestState::Downloaded:
                            message += "downloaded";
                            break;
                        case TileRequestState::MemoryCacheHit:
                            message += "memory cache hit";
                            break;
                        case TileRequestState::DiskCacheHit:
                            message += "disk cache hit";
                            break;
                        case TileRequestState::Revalidated:
                            message += "HTTP cache revalidated";
                            break;
                        case TileRequestState::Failed:
                            if (result.error.starts_with(
                                    "Request skipped because"))
                            {
                                message += "skipped: " + result.error;
                            }
                            else
                            {
                                message += result.error.empty()
                                    ? "failed"
                                    : "failed: " + result.error;
                            }
                            break;
                    }
                    ReportDiagnostic(message);
                }
                catch (const std::exception& error)
                {
                    ReportDiagnosticFailure(error.what());
                }
                catch (...)
                {
                    ReportDiagnosticFailure(
                        "Tile request diagnostic reporting failed");
                }
            }

            [[nodiscard]] std::shared_ptr<TileDiskCache>
                TryEnsureDiskCache(std::string& diagnostic)
            {
                try
                {
                    const std::lock_guard cacheLock(cacheMutex);
                    if (diskCacheUnavailable)
                    {
                        return {};
                    }
                    return EnsureDiskCache();
                }
                catch (const std::exception& error)
                {
                    diagnostic = DisableDiskCache({}, error);
                    return {};
                }
            }

            [[nodiscard]] std::optional<EncodedTile> TryGetDiskCache(
                const TileKey& key,
                const std::shared_ptr<TileDiskCache>& cache)
            {
                if (cache == nullptr)
                {
                    return std::nullopt;
                }
                try
                {
                    return cache->Get(key);
                }
                catch (const std::exception& error)
                {
                    ReportDiskCacheDiagnostic(
                        DisableDiskCache(cache, error));
                    return std::nullopt;
                }
            }

            void TryRemoveDiskCache(
                const TileKey& key,
                const std::shared_ptr<TileDiskCache>& cache)
            {
                if (cache == nullptr)
                {
                    return;
                }
                try
                {
                    cache->Remove(key);
                }
                catch (const std::exception& error)
                {
                    ReportDiskCacheDiagnostic(
                        DisableDiskCache(cache, error));
                }
            }

            [[nodiscard]] std::uint64_t NextSequence()
            {
                if (sequence == std::numeric_limits<std::uint64_t>::max())
                    throw CoreError("Tile request sequence overflowed");
                return ++sequence;
            }

            void WorkerLoop()
            {
                for (;;)
                {
                    QueueItem item;
                    {
                        std::unique_lock lock(mutex);
                        condition.wait(
                            lock, [this] { return stopping || !queue.empty(); });
                        if (stopping)
                            return;
                        item = queue.top();
                        queue.pop();
                    }

                    auto cancellation =
                        std::make_shared<TileCancellationToken>();
                    {
                        const std::lock_guard lock(mutex);
                        const auto pendingPosition = pending.find(item.key);
                        if (stopping ||
                            pendingPosition == pending.end() ||
                            pendingPosition->second.generation != item.generation ||
                            pendingPosition->second.sequence != item.sequence)
                        {
                            continue;
                        }
                        activeCancellations.emplace(item.key, cancellation);
                    }

                    const TileRequestResult result =
                        Process(item.key, *cancellation);
                    if (!cancellation->IsCancellationRequested())
                    {
                        ReportRequestResult(result);
                    }
                    std::vector<TileManager::Callback> callbacks;
                    const auto callbackGeneration = item.generation;
                    {
                        const std::lock_guard lock(mutex);
                        const auto pendingPosition = pending.find(item.key);
                        if (!stopping &&
                            pendingPosition != pending.end() &&
                            pendingPosition->second.generation == item.generation &&
                            pendingPosition->second.sequence == item.sequence &&
                            item.generation == generation &&
                            !cancellation->IsCancellationRequested())
                        {
                            callbacks = std::move(
                                pendingPosition->second.callbacks);
                            pending.erase(pendingPosition);
                        }
                    }

                    for (const TileManager::Callback& callback : callbacks)
                    {
                        const std::lock_guard dispatchLock(dispatchMutex);
                        {
                            const std::lock_guard lock(mutex);
                            if (stopping ||
                                callbackGeneration != generation ||
                                cancellation->IsCancellationRequested())
                                break;
                        }
                        try
                        {
                            callback(result);
                        }
                        catch (...)
                        {
                            const std::lock_guard lock(mutex);
                            if (!callbackException)
                                callbackException = std::current_exception();
                        }
                    }
                    {
                        const std::lock_guard lock(mutex);
                        const auto [first, last] =
                            activeCancellations.equal_range(item.key);
                        for (auto active = first; active != last; ++active)
                        {
                            if (active->second == cancellation)
                            {
                                activeCancellations.erase(active);
                                break;
                            }
                        }
                    }
                    condition.notify_all();
                }
            }

            [[nodiscard]] std::optional<TileMemoryCacheEntry> GetMemory(
                const TileKey& key, const std::int64_t now)
            {
                return memoryCache->GetFreshEntry(key, now);
            }

            void Commit(
                const TileKey& key,
                const TileDownload& download,
                const std::shared_ptr<const TileImage>& image,
                const std::span<const std::uint8_t> encodedBytes,
                const TileCancellationToken& cancellation)
            {
                std::string diagnostic;
                {
                    const std::shared_lock commitLock(cacheCommitMutex);
                    if (cancellation.IsCancellationRequested())
                        return;

                    const std::shared_ptr<TileDiskCache> cache =
                        TryEnsureDiskCache(diagnostic);
                    if (cache)
                    {
                        try
                        {
                            if (download.shouldCache)
                            {
                                if (!encodedBytes.empty())
                                    cache->Put(
                                        key, encodedBytes, download.metadata);
                            }
                            else
                            {
                                cache->Remove(key);
                            }
                        }
                        catch (const std::exception& error)
                        {
                            diagnostic =
                                DisableDiskCache(cache, error);
                        }
                    }

                    if (download.shouldCache &&
                        image &&
                        download.metadata.expiresAt > UnixNow() &&
                        image->ByteSize() <= options.memoryCacheBytes)
                    {
                        memoryCache->Put(
                            key, image, download.metadata.expiresAt);
                    }
                }
                ReportDiskCacheDiagnostic(diagnostic);
            }

            [[nodiscard]] bool FailureIsRecent(
                const TileKey& key, const std::int64_t now)
            {
                if (options.failedRequestRetrySeconds == 0)
                    return false;

                const std::lock_guard lock(mutex);
                const auto cutoff = now - options.failedRequestRetrySeconds;
                for (auto position = failureTimes.begin();
                     position != failureTimes.end();)
                {
                    if (position->second <= cutoff)
                        position = failureTimes.erase(position);
                    else
                        ++position;
                }
                return failureTimes.find(key) != failureTimes.end();
            }

            void RecordFailure(
                const TileKey& key, const std::int64_t now)
            {
                if (options.failedRequestRetrySeconds == 0)
                    return;
                const std::lock_guard lock(mutex);
                if (failureTimes.size() >= kMaximumFailureRecords &&
                    failureTimes.find(key) == failureTimes.end())
                {
                    const auto oldest = std::min_element(
                        failureTimes.begin(), failureTimes.end(),
                        [](const auto& left, const auto& right)
                        {
                            return left.second < right.second;
                        });
                    if (oldest != failureTimes.end())
                        failureTimes.erase(oldest);
                }
                failureTimes[key] = now;
            }

            void ClearFailure(const TileKey& key)
            {
                const std::lock_guard lock(mutex);
                failureTimes.erase(key);
            }

            [[nodiscard]] TileRequestResult Process(
                const TileKey& key,
                const TileCancellationToken& cancellation)
            {
                TileRequestResult result;
                result.key = key;
                try
                {
                    if (cancellation.IsCancellationRequested())
                        return result;

                    const std::int64_t now = UnixNow();
                    if (auto entry = GetMemory(key, now))
                    {
                        if (cancellation.IsCancellationRequested())
                            return result;
                        result.state = TileRequestState::MemoryCacheHit;
                        result.cacheable = true;
                        result.expiresAt = entry->expiresAt;
                        result.image = std::move(entry->image);
                        ClearFailure(key);
                        return result;
                    }

                    std::optional<EncodedTile> cached;
                    std::string diagnostic;
                    const std::shared_ptr<TileDiskCache> disk =
                        TryEnsureDiskCache(diagnostic);
                    ReportDiskCacheDiagnostic(diagnostic);
                    cached = TryGetDiskCache(key, disk);
                    std::shared_ptr<const TileImage> cachedImage;
                    if (cached)
                    {
                        try
                        {
                            cachedImage = source.Decode(cached->bytes);
                        }
                        catch (const std::exception&)
                        {
                            if (!cancellation.IsCancellationRequested())
                            {
                                TryRemoveDiskCache(key, disk);
                            }
                            cached.reset();
                        }
                    }

                    if (cached &&
                        cached->metadata.expiresAt > UnixNow())
                    {
                        if (cancellation.IsCancellationRequested())
                            return result;
                        result.image = cachedImage;
                        result.state = TileRequestState::DiskCacheHit;
                        result.cacheable = true;
                        result.expiresAt = cached->metadata.expiresAt;
                        const TileDownload download{
                            false, true, cachedImage, {}, cached->metadata};
                        Commit(key, download, cachedImage, {}, cancellation);
                        ClearFailure(key);
                        return result;
                    }

                    if (FailureIsRecent(key, UnixNow()))
                    {
                        result.error =
                            "Request skipped because an earlier tile request "
                            "is still within its retry window";
                        return result;
                    }

                    const TileCacheMetadata* metadata =
                        cached ? &cached->metadata : nullptr;
                    TileDownload download =
                        source.Download(
                            key.coordinate, metadata, cancellation);
                    if (cancellation.IsCancellationRequested())
                        return result;

                    if (download.notModified)
                    {
                        if (!cached || !cachedImage)
                            throw CoreError(
                                "Tile revalidation returned no cached image");
                        download.image = cachedImage;
                        Commit(
                            key, download, download.image, cached->bytes,
                            cancellation);
                        if (cancellation.IsCancellationRequested())
                            return result;
                        result.image = std::move(download.image);
                        result.state = TileRequestState::Revalidated;
                        result.cacheable = download.shouldCache;
                        result.expiresAt = download.metadata.expiresAt;
                    }
                    else
                    {
                        Commit(
                            key, download, download.image, download.encodedBytes,
                            cancellation);
                        if (cancellation.IsCancellationRequested())
                            return result;
                        result.image = std::move(download.image);
                        result.state = TileRequestState::Downloaded;
                        result.cacheable = download.shouldCache;
                        result.expiresAt = download.metadata.expiresAt;
                    }
                    ClearFailure(key);
                    return result;
                }
                catch (const std::exception& error)
                {
                    if (!cancellation.IsCancellationRequested())
                    {
                        result.error = error.what();
                        RecordFailure(key, UnixNow());
                    }
                    return result;
                }
                catch (...)
                {
                    if (!cancellation.IsCancellationRequested())
                    {
                        result.error = "Unknown tile operation failure";
                        RecordFailure(key, UnixNow());
                        const std::lock_guard lock(mutex);
                        if (!callbackException)
                            callbackException = std::current_exception();
                    }
                    return result;
                }
            }

            TileProvider provider;
            TileManagerOptions options;
            TileSource source;
            std::shared_ptr<TileMemoryCache> memoryCache;
            std::shared_ptr<TileDiskCache> diskCache;

            mutable std::mutex mutex;
            mutable std::recursive_mutex dispatchMutex;
            mutable std::mutex cacheMutex;
            std::shared_mutex cacheCommitMutex;
            std::condition_variable condition;
            std::priority_queue<QueueItem> queue;
            std::unordered_map<TileKey, Pending, TileKeyHash> pending;
            std::unordered_multimap<
                TileKey, std::shared_ptr<TileCancellationToken>, TileKeyHash>
                activeCancellations;
            std::unordered_map<TileKey, std::int64_t, TileKeyHash> failureTimes;
            std::vector<std::thread> workers;
            std::exception_ptr callbackException;
            std::uint64_t generation = 0;
            std::uint64_t sequence = 0;
            bool diskCacheUnavailable = false;
            bool stopping = false;
        };

    public:
        Impl(
            TileProvider providerValue,
            TileManagerOptions optionsValue,
            std::shared_ptr<TileHttpClient> httpClient)
            : provider(std::move(providerValue)),
              state(std::make_shared<State>(
                  provider,
                  std::move(optionsValue),
                  std::move(httpClient)))
        {
            state->Start(state);
        }

        ~Impl()
        {
            state->Stop();
        }

        void RequestTiles(
            const std::span<const TileRequest> requests,
            TileManager::Callback callback)
        {
            state->RequestTiles(requests, std::move(callback));
        }

        void RequestVisibleTiles(
            const int matrixLevel, const Extent& extent,
            TileManager::Callback callback)
        {
            state->RequestVisibleTiles(
                matrixLevel, extent, std::move(callback));
        }

        void CancelAll() noexcept
        {
            state->CancelAll();
        }

        void CancelTiles(const std::span<const TileKey> keys)
        {
            state->CancelTiles(keys);
        }

        void ClearCache()
        {
            state->ClearCache();
        }

        [[nodiscard]] std::size_t PendingCount() const noexcept
        {
            return state->PendingCount();
        }

        [[nodiscard]] bool IsIdle() const noexcept
        {
            return PendingCount() == 0;
        }

        void RethrowCallbackException() const
        {
            state->RethrowCallbackException();
        }

        [[nodiscard]] const TileProvider& Provider() const noexcept
        {
            return provider;
        }

        TileProvider provider;
        std::shared_ptr<State> state;
    };

    TileManager::TileManager(
        TileProvider provider,
        TileManagerOptions options,
        std::shared_ptr<TileHttpClient> httpClient)
        : _impl(std::make_unique<Impl>(
              provider, std::move(options), std::move(httpClient)))
    {
    }

    TileManager::~TileManager() = default;

    void TileManager::RequestTiles(
        const std::span<const TileRequest> requests, Callback callback)
    {
        if (!callback)
            throw InvalidArgument("Tile request callback is required");
        for (const TileRequest& request : requests)
        {
            if (!std::isfinite(request.priority))
                throw InvalidArgument("Tile request priority must be finite");
            if (!_impl->Provider().TileExtent(request.coordinate))
            {
                throw InvalidArgument(
                    "Tile request coordinate is outside the provider matrix");
            }
        }
        _impl->RequestTiles(requests, std::move(callback));
    }

    void TileManager::RequestVisibleTiles(
        const int matrixLevel, const Extent& extent, Callback callback)
    {
        if (!callback)
            throw InvalidArgument("Tile request callback is required");
        _impl->RequestVisibleTiles(
            matrixLevel, extent, std::move(callback));
    }

    void TileManager::CancelAll() noexcept
    {
        _impl->CancelAll();
    }

    void TileManager::CancelTiles(
        const std::span<const TileKey> keys)
    {
        _impl->CancelTiles(keys);
    }

    void TileManager::ClearCache()
    {
        _impl->ClearCache();
    }

    std::size_t TileManager::PendingCount() const noexcept
    {
        return _impl->PendingCount();
    }

    bool TileManager::IsIdle() const noexcept
    {
        return _impl->IsIdle();
    }

    void TileManager::RethrowCallbackException() const
    {
        _impl->RethrowCallbackException();
    }
}
