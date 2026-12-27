// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileManager.h
 * @brief Declares asynchronous tile requests, caching, and worker scheduling.
 *
 * TileManager performs network, SQLite, and decoding work on a bounded worker
 * pool. It deduplicates stable provider/level/column/row identities and makes
 * obsolete completion callbacks harmless after cancellation.
 */
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "mapwingis/core/Api.h"
#include "mapwingis/tiles/TileSource.h"
#include "mapwingis/tiles/TileCache.h"

namespace mwg
{
    struct TileManagerOptions
    {
        std::size_t workerCount = 2;
        std::size_t memoryCacheBytes = 64 * 1024 * 1024;
        std::size_t diskCacheBytes = 512 * 1024 * 1024;
        std::filesystem::path diskCachePath;
        std::int64_t failedRequestRetrySeconds = 60;
        TileDiagnosticCallback diagnosticCallback;
        std::shared_ptr<TileMemoryCache> memoryCache;
    };

    struct TileRequest
    {
        TileCoordinate coordinate;
        double priority = 0.0;
    };

    enum class TileRequestState : int
    {
        Downloaded,
        MemoryCacheHit,
        DiskCacheHit,
        Revalidated,
        Failed,
    };

    struct TileRequestResult
    {
        TileKey key;
        TileRequestState state = TileRequestState::Failed;
        std::shared_ptr<const TileImage> image;
        bool cacheable = false;
        std::int64_t expiresAt = 0;
        std::string error;
    };

    /// Bounded asynchronous manager for one tile provider.
    ///
    /// Request callbacks may run on any worker thread and must not throw. Use
    /// RethrowCallbackException to observe the first retained callback failure.
    /// The manager joins all workers and discards pending callbacks on
    /// destruction.
    class MWG_CORE_API TileManager
    {
    public:
        using Callback = std::function<void(const TileRequestResult&)>;

        explicit TileManager(
            TileProvider provider,
            TileManagerOptions options = {},
            std::shared_ptr<TileHttpClient> httpClient = {});
        ~TileManager();

        TileManager(const TileManager&) = delete;
        TileManager& operator=(const TileManager&) = delete;

        void RequestTiles(std::span<const TileRequest> requests, Callback callback);
        void RequestVisibleTiles(
            int matrixLevel, const Extent& extent, Callback callback);
        /// Cancels only matching queued or active requests.
        void CancelTiles(std::span<const TileKey> keys);
        void CancelAll() noexcept;
        void ClearCache();
        [[nodiscard]] std::size_t PendingCount() const noexcept;
        [[nodiscard]] bool IsIdle() const noexcept;
        void RethrowCallbackException() const;

    private:
        class Impl;
        std::unique_ptr<Impl> _impl;
    };
}
