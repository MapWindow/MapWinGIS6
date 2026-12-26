// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileManager.cpp
 * @brief Implements bounded tile scheduling, cache lookup, and cancellation.
 */
#include "mapwingis/tiles/TileManager.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <limits>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mapwingis/core/Error.h"

namespace mwg
{
    namespace
    {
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
    public:
        struct QueueItem
        {
            TileKey key;
            double priority = 0.0;
            std::uint64_t generation = 0;

            [[nodiscard]] bool operator<(const QueueItem& other) const noexcept
            {
                if (priority != other.priority)
                    return priority > other.priority;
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
        };

        Impl(
            TileProvider providerValue,
            TileManagerOptions optionsValue,
            std::shared_ptr<TileHttpClient> httpClient)
            : provider(std::move(providerValue)),
              options(std::move(optionsValue)),
              source(provider, httpClient ? std::move(httpClient) :
                                            std::make_shared<WinHttpTileClient>()),
              memoryCache(options.memoryCacheBytes)
        {
            if (options.workerCount == 0)
                throw InvalidArgument("Tile manager requires at least one worker");
            if (options.failedRequestRetrySeconds < 0)
                throw InvalidArgument("Tile failure retry interval cannot be negative");
            if (!options.diskCachePath.empty())
            {
                diskCache = std::make_unique<TileDiskCache>(
                    options.diskCachePath, options.diskCacheBytes);
            }

            workers.reserve(options.workerCount);
            try
            {
                for (std::size_t index = 0; index < options.workerCount; ++index)
                    workers.emplace_back([this] { WorkerLoop(); });
            }
            catch (...)
            {
                {
                    const std::lock_guard lock(mutex);
                    stopping = true;
                }
                condition.notify_all();
                for (std::thread& worker : workers)
                {
                    if (worker.joinable())
                        worker.join();
                }
                throw;
            }
        }

        ~Impl()
        {
            {
                const std::lock_guard lock(mutex);
                stopping = true;
                queue = {};
                pending.clear();
                for (const auto& [key, active] : activeCancellations)
                    active->Cancel();
            }
            condition.notify_all();
            for (std::thread& worker : workers)
            {
                if (worker.joinable())
                    worker.join();
            }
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

                auto cancellation = std::make_shared<TileCancellationToken>();
                {
                    const std::lock_guard lock(mutex);
                    const auto pendingPosition = pending.find(item.key);
                    if (pendingPosition == pending.end() ||
                        pendingPosition->second.generation != item.generation)
                    {
                        continue;
                    }
                    activeCancellations[item.key] = cancellation;
                }

                const TileRequestResult result =
                    Process(item.key, *cancellation);
                std::vector<Callback> callbacks;
                {
                    const std::lock_guard lock(mutex);
                    const auto activePosition = activeCancellations.find(item.key);
                    if (activePosition != activeCancellations.end() &&
                        activePosition->second == cancellation)
                    {
                        activeCancellations.erase(activePosition);
                    }
                    const auto pendingPosition = pending.find(item.key);
                    if (pendingPosition != pending.end() &&
                        pendingPosition->second.generation == item.generation &&
                        item.generation == generation &&
                        !cancellation->IsCancellationRequested())
                    {
                        callbacks = std::move(pendingPosition->second.callbacks);
                        pending.erase(pendingPosition);
                    }
                }

                for (const Callback& callback : callbacks)
                {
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
                condition.notify_all();
            }
        }

        [[nodiscard]] TileRequestResult Process(
            const TileKey& key, const TileCancellationToken& cancellation)
        {
            TileRequestResult result;
            result.key = key;
            try
            {
                if (cancellation.IsCancellationRequested())
                    return result;

                if (auto image = memoryCache.Get(key))
                {
                    result.state = TileRequestState::MemoryCacheHit;
                    result.image = std::move(image);
                    return result;
                }

                std::optional<EncodedTile> cached;
                if (diskCache)
                    cached = diskCache->Get(key);
                if (cached && cached->metadata.expiresAt > UnixNow())
                {
                    result.image = source.Decode(cached->bytes);
                    if (cancellation.IsCancellationRequested())
                        return result;
                    memoryCache.Put(key, result.image);
                    result.state = TileRequestState::DiskCacheHit;
                    return result;
                }

                {
                    const std::lock_guard lock(mutex);
                    const auto failure = failureTimes.find(key);
                    if (failure != failureTimes.end() &&
                        failure->second > UnixNow() - options.failedRequestRetrySeconds)
                    {
                        result.error = "Tile request failed recently and will be retried later";
                        return result;
                    }
                }

                const TileCacheMetadata* metadata =
                    cached ? &cached->metadata : nullptr;
                const TileDownload download =
                    source.Download(key.coordinate, metadata, cancellation);
                if (cancellation.IsCancellationRequested())
                    return result;
                if (download.notModified)
                {
                    if (!cached)
                        throw CoreError("Tile revalidation returned no cached image");
                    if (diskCache)
                    {
                        if (download.shouldCache)
                        {
                            diskCache->Put(
                                key, cached->bytes, download.metadata);
                        }
                        else
                        {
                            diskCache->Remove(key);
                        }
                    }
                    result.image = source.Decode(cached->bytes);
                    if (cancellation.IsCancellationRequested())
                        return result;
                    if (download.shouldCache)
                        memoryCache.Put(key, result.image);
                    result.state = TileRequestState::Revalidated;
                    return result;
                }

                if (diskCache && download.shouldCache)
                {
                    diskCache->Put(
                        key, download.encodedBytes, download.metadata);
                }
                result.image = download.image;
                if (cancellation.IsCancellationRequested())
                    return result;
                if (download.shouldCache)
                    memoryCache.Put(key, result.image);
                result.state = TileRequestState::Downloaded;
                return result;
            }
            catch (const std::exception& error)
            {
                if (!cancellation.IsCancellationRequested())
                {
                    result.error = error.what();
                    const std::lock_guard lock(mutex);
                    failureTimes[key] = UnixNow();
                }
                return result;
            }
            catch (...)
            {
                if (!cancellation.IsCancellationRequested())
                {
                    result.error = "Unknown tile operation failure";
                    const std::lock_guard lock(mutex);
                    failureTimes[key] = UnixNow();
                    if (!callbackException)
                        callbackException = std::current_exception();
                }
                return result;
            }
        }

        TileProvider provider;
        TileManagerOptions options;
        TileSource source;
        TileMemoryCache memoryCache;
        std::unique_ptr<TileDiskCache> diskCache;

        mutable std::mutex mutex;
        std::condition_variable condition;
        std::priority_queue<QueueItem> queue;
        std::unordered_map<TileKey, Pending, TileKeyHash> pending;
        std::unordered_map<TileKey, std::shared_ptr<TileCancellationToken>, TileKeyHash>
            activeCancellations;
        std::unordered_map<TileKey, std::int64_t, TileKeyHash> failureTimes;
        std::vector<std::thread> workers;
        std::exception_ptr callbackException;
        std::uint64_t generation = 0;
        bool stopping = false;
    };

    TileManager::TileManager(
        TileProvider provider,
        TileManagerOptions options,
        std::shared_ptr<TileHttpClient> httpClient)
        : _impl(std::make_unique<Impl>(
              std::move(provider), std::move(options), std::move(httpClient)))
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
            if (!_impl->provider.TileExtent(request.coordinate))
                throw InvalidArgument("Tile request coordinate is outside the provider matrix");
        }

        bool accepted = false;
        {
            const std::lock_guard lock(_impl->mutex);
            if (_impl->stopping)
                throw CoreError("Tile manager is stopping");

            for (const TileRequest& request : requests)
            {
                const TileKey key{std::string(_impl->provider.Id()), request.coordinate};
                const auto existing = _impl->pending.find(key);
                if (existing != _impl->pending.end() &&
                    existing->second.generation == _impl->generation)
                {
                    existing->second.callbacks.push_back(callback);
                    continue;
                }

                _impl->pending[key] = {{callback}, _impl->generation};
                _impl->queue.push({key, request.priority, _impl->generation});
                accepted = true;
            }
        }
        if (accepted)
            _impl->condition.notify_all();
    }

    void TileManager::RequestVisibleTiles(
        const int matrixLevel, const Extent& extent, Callback callback)
    {
        const std::vector<TileCoordinate> coordinates =
            _impl->provider.VisibleCoordinates(matrixLevel, extent);
        std::vector<TileRequest> requests;
        requests.reserve(coordinates.size());
        const double centerX = extent.CenterX();
        const double centerY = extent.CenterY();
        for (const TileCoordinate& coordinate : coordinates)
        {
            const auto tileExtent = _impl->provider.TileExtent(coordinate);
            if (!tileExtent)
                throw CoreError("Visible tile coordinate has no extent");
            const double deltaX = tileExtent->CenterX() - centerX;
            const double deltaY = tileExtent->CenterY() - centerY;
            requests.push_back({coordinate, deltaX * deltaX + deltaY * deltaY});
        }
        RequestTiles(requests, std::move(callback));
    }

    void TileManager::CancelAll() noexcept
    {
        {
            const std::lock_guard lock(_impl->mutex);
            ++_impl->generation;
            _impl->queue = {};
            _impl->pending.clear();
            for (const auto& [key, cancellation] : _impl->activeCancellations)
                cancellation->Cancel();
        }
        _impl->condition.notify_all();
    }

    void TileManager::ClearCache()
    {
        CancelAll();
        _impl->memoryCache.Clear();
        if (_impl->diskCache)
            _impl->diskCache->Clear();
    }

    std::size_t TileManager::PendingCount() const noexcept
    {
        const std::lock_guard lock(_impl->mutex);
        return _impl->pending.size();
    }

    bool TileManager::IsIdle() const noexcept
    {
        const std::lock_guard lock(_impl->mutex);
        return _impl->pending.empty();
    }

    void TileManager::RethrowCallbackException() const
    {
        const std::lock_guard lock(_impl->mutex);
        if (_impl->callbackException)
            std::rethrow_exception(_impl->callbackException);
    }
}
