// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileCache.h
 * @brief Declares decoded-image RAM caching and encoded-tile SQLite caching.
 *
 * Both caches use provider-independent tile keys and are safe for concurrent
 * access. Cache data ownership remains alive while callers retain a returned
 * shared image.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "mapwingis/core/Api.h"
#include "mapwingis/tiles/TileProvider.h"

namespace mwg
{
    struct TileKey
    {
        std::string providerId;
        TileCoordinate coordinate;

        [[nodiscard]] bool operator==(const TileKey&) const noexcept = default;
    };

    struct TileImage
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> rgba;

        [[nodiscard]] std::size_t ByteSize() const noexcept
        {
            return rgba.size();
        }
    };

    struct TileCacheMetadata
    {
        std::int64_t storedAt = 0;
        std::int64_t expiresAt = 0;
        std::string etag;
        std::string lastModified;
    };

    struct EncodedTile
    {
        std::vector<std::uint8_t> bytes;
        TileCacheMetadata metadata;
    };

    struct TileMemoryCacheEntry
    {
        std::shared_ptr<const TileImage> image;
        std::int64_t expiresAt = 0;
    };

    /// Thread-safe byte-bounded LRU cache of decoded RGBA images.
    class MWG_CORE_API TileMemoryCache
    {
    public:
        explicit TileMemoryCache(std::size_t maximumBytes);
        ~TileMemoryCache();

        TileMemoryCache(const TileMemoryCache&) = delete;
        TileMemoryCache& operator=(const TileMemoryCache&) = delete;

        [[nodiscard]] std::shared_ptr<const TileImage> Get(const TileKey& key);
        [[nodiscard]] std::shared_ptr<const TileImage> GetFresh(
            const TileKey& key, std::int64_t now);
        [[nodiscard]] std::optional<TileMemoryCacheEntry> GetFreshEntry(
            const TileKey& key, std::int64_t now);
        void Put(const TileKey& key, std::shared_ptr<const TileImage> image);
        void Put(
            const TileKey& key, std::shared_ptr<const TileImage> image,
            std::int64_t expiresAt);
        [[nodiscard]] std::size_t SizeBytes() const noexcept;
        [[nodiscard]] std::size_t EntryCount() const noexcept;
        void Clear() noexcept;

    private:
        class Impl;
        std::unique_ptr<Impl> _impl;
    };

    /// Thread-safe persistent cache of encoded bytes and HTTP validators.
    ///
    /// SQLite access is serialized by this instance and is intended to run on
    /// background workers, never on the rendering thread.
    class MWG_CORE_API TileDiskCache
    {
    public:
        TileDiskCache(const std::filesystem::path& path, std::size_t maximumBytes);
        ~TileDiskCache();

        TileDiskCache(const TileDiskCache&) = delete;
        TileDiskCache& operator=(const TileDiskCache&) = delete;

        [[nodiscard]] std::optional<EncodedTile> Get(const TileKey& key);
        void Put(const TileKey& key, std::span<const std::uint8_t> bytes,
                 const TileCacheMetadata& metadata);
        void Remove(const TileKey& key);
        [[nodiscard]] std::size_t SizeBytes() const;
        [[nodiscard]] std::size_t EntryCount() const;
        void Clear();
        void EnforceSizeLimit();

    private:
        class Impl;
        std::unique_ptr<Impl> _impl;
    };
}
