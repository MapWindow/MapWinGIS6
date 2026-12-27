// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileSource.h
 * @brief Declares HTTP retrieval, cancellation, and image decoding for tiles.
 *
 * Tile HTTP clients are injectable so core tests do not depend on the public
 * tile service. The production client uses WinHTTP and the source decodes
 * responses through GDAL on the calling worker thread.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mapwingis/core/Api.h"
#include "mapwingis/tiles/TileCache.h"
#include "mapwingis/tiles/TileProvider.h"

namespace mwg
{
    /// Callback messages are borrowed only for the duration of the call.
    /// TileManager may invoke the callback concurrently on its worker threads.
    using TileDiagnosticCallback = std::function<void(std::string_view)>;

    class MWG_CORE_API TileCancellationToken
    {
    public:
        void Cancel() noexcept;
        [[nodiscard]] bool IsCancellationRequested() const noexcept;

    private:
        std::atomic_bool _cancelled{false};
    };

    struct TileHttpRequest
    {
        std::string url;
        std::string userAgent;
        std::string ifNoneMatch;
        std::string ifModifiedSince;
    };

    struct TileHttpResponse
    {
        int statusCode = 0;
        std::string cacheControl;
        std::string expires;
        std::string date;
        std::string age;
        std::string etag;
        std::string lastModified;
        std::string proxyStatus;
        std::vector<std::uint8_t> bytes;
    };

    /// HTTP transport boundary used by TileSource.
    ///
    /// Implementations run on TileManager worker threads. Get may return a
    /// non-success status; transport failures throw CoreError.
    class MWG_CORE_API TileHttpClient
    {
    public:
        virtual ~TileHttpClient();
        [[nodiscard]] virtual TileHttpResponse Get(
            const TileHttpRequest& request,
            const TileCancellationToken& cancellationToken) = 0;
    };

    /// Synchronous WinHTTP transport. TileManager calls it off-thread.
    /// The client is safe for concurrent calls and reuses sessions by User-Agent.
    class MWG_CORE_API WinHttpTileClient final : public TileHttpClient
    {
    public:
        WinHttpTileClient();
        ~WinHttpTileClient() override;

        [[nodiscard]] TileHttpResponse Get(
            const TileHttpRequest& request,
            const TileCancellationToken& cancellationToken) override;

    private:
        class Impl;
        std::shared_ptr<Impl> _impl;
    };

    struct TileDownload
    {
        bool notModified = false;
        bool shouldCache = true;
        std::shared_ptr<const TileImage> image;
        std::vector<std::uint8_t> encodedBytes;
        TileCacheMetadata metadata;
    };

    /// Downloads and decodes one tile on the caller's worker thread.
    ///
    /// TileSource is safe to use concurrently when its client is thread-safe.
    class MWG_CORE_API TileSource
    {
    public:
        TileSource(
            TileProvider provider,
            std::shared_ptr<TileHttpClient> httpClient,
            TileDiagnosticCallback diagnosticCallback = {});
        ~TileSource();

        TileSource(const TileSource&) = delete;
        TileSource& operator=(const TileSource&) = delete;

        [[nodiscard]] TileDownload Download(
            const TileCoordinate& coordinate,
            const TileCacheMetadata* cachedMetadata,
            const TileCancellationToken& cancellationToken);
        [[nodiscard]] std::shared_ptr<const TileImage> Decode(
            std::span<const std::uint8_t> encodedBytes) const;

    private:
        class Impl;
        std::unique_ptr<Impl> _impl;
    };
}
