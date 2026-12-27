// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileCacheTests.cpp
 * @brief Tests RAM LRU ownership and SQLite persistence, metadata, and
 *        byte-limit eviction.
 */
#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "TestData.h"
#include "mapwingis/tiles/TileCache.h"

using namespace mwg;

namespace
{
    [[nodiscard]] std::shared_ptr<const TileImage> Image(const std::size_t bytes)
    {
        auto image = std::make_shared<TileImage>();
        image->rgba.resize(bytes);
        return image;
    }

    [[nodiscard]] TileKey Key(const int level, const std::int64_t column)
    {
        return {"test", {level, column, 0}};
    }
}

TEST(TileMemoryCache, UsesLruEvictionWhileRetainedImagesStayAlive)
{
    TileMemoryCache cache(16);
    const auto retained = Image(8);
    cache.Put(Key(1, 1), retained);
    cache.Put(Key(1, 2), Image(8));
    ASSERT_EQ(cache.EntryCount(), 2u);

    EXPECT_NE(cache.Get(Key(1, 1)), nullptr);
    cache.Put(Key(1, 3), Image(8));

    EXPECT_NE(cache.Get(Key(1, 1)), nullptr);
    EXPECT_EQ(cache.Get(Key(1, 2)), nullptr);
    EXPECT_EQ(cache.EntryCount(), 2u);
    EXPECT_EQ(cache.SizeBytes(), 16u);
    EXPECT_EQ(retained->ByteSize(), 8u);
}

TEST(TileMemoryCache, ReplacesEntriesAndRejectsOversizedImages)
{
    TileMemoryCache cache(8);
    cache.Put(Key(1, 1), Image(4));
    cache.Put(Key(1, 1), Image(8));
    cache.Put(Key(1, 2), Image(9));

    EXPECT_EQ(cache.EntryCount(), 1u);
    EXPECT_EQ(cache.SizeBytes(), 8u);
    EXPECT_EQ(cache.Get(Key(1, 2)), nullptr);
}

TEST(TileMemoryCache, ExpiresEntriesIndividually)
{
    TileMemoryCache cache(16);
    cache.Put(Key(1, 1), Image(8), 10);
    cache.Put(Key(1, 2), Image(8), 100);

    EXPECT_EQ(cache.GetFresh(Key(1, 1), 10), nullptr);
    EXPECT_NE(cache.GetFresh(Key(1, 2), 10), nullptr);
    EXPECT_EQ(cache.EntryCount(), 1u);
}

TEST(TileMemoryCache, ReturnsExpirationWithFreshImage)
{
    TileMemoryCache cache(16);
    const auto image = Image(8);
    cache.Put(Key(1, 1), image, 10);

    const auto entry = cache.GetFreshEntry(Key(1, 1), 9);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->image, image);
    EXPECT_EQ(entry->expiresAt, 10);
    EXPECT_FALSE(cache.GetFreshEntry(Key(1, 1), 10).has_value());
}

TEST(TileDiskCache, TouchedTilesRetainTheirRecentAccessOrder)
{
    const test::TempDirectory directory;
    TileDiskCache cache(directory.Path() / "tiles.sqlite", 8);
    const std::vector<std::uint8_t> bytes{1, 2, 3, 4};

    cache.Put(Key(1, 1), bytes, {1, 10, "", ""});
    cache.Put(Key(1, 2), bytes, {1, 10, "", ""});
    ASSERT_TRUE(cache.Get(Key(1, 1)).has_value());
    cache.Put(Key(1, 3), bytes, {1, 10, "", ""});

    EXPECT_TRUE(cache.Get(Key(1, 1)).has_value());
    EXPECT_FALSE(cache.Get(Key(1, 2)).has_value());
    EXPECT_TRUE(cache.Get(Key(1, 3)).has_value());
}

TEST(TileDiskCache, OversizedWritesPreserveExistingEntries)
{
    const test::TempDirectory directory;
    TileDiskCache cache(directory.Path() / "tiles.sqlite", 8);
    cache.Put(Key(1, 1), std::vector<std::uint8_t>(8, 1), {1, 10, "", ""});

    cache.Put(Key(1, 2), std::vector<std::uint8_t>(9, 2), {1, 10, "", ""});

    EXPECT_EQ(cache.EntryCount(), 1u);
    EXPECT_EQ(cache.SizeBytes(), 8u);
    EXPECT_TRUE(cache.Get(Key(1, 1)).has_value());
    EXPECT_FALSE(cache.Get(Key(1, 2)).has_value());
}

TEST(TileDiskCache, EnforcesLimitWhenReopeningWithASmallerBudget)
{
    const test::TempDirectory directory;
    const auto path = directory.Path() / "tiles.sqlite";
    {
        TileDiskCache cache(path, 16);
        cache.Put(
            Key(1, 1), std::vector<std::uint8_t>(8, 1), {1, 10, "", ""});
        cache.Put(
            Key(1, 2), std::vector<std::uint8_t>(8, 2), {2, 10, "", ""});
    }

    TileDiskCache reopened(path, 8);

    EXPECT_EQ(reopened.EntryCount(), 1u);
    EXPECT_EQ(reopened.SizeBytes(), 8u);
}

TEST(TileDiskCache, CoordinatesAccountingAcrossInstances)
{
    const test::TempDirectory directory;
    const auto path = directory.Path() / "tiles.sqlite";
    TileDiskCache first(path, 8);
    TileDiskCache second(path, 8);

    first.Put(
        Key(1, 1), std::vector<std::uint8_t>(4, 1), {1, 10, "", ""});
    second.Put(
        Key(1, 2), std::vector<std::uint8_t>(4, 2), {2, 10, "", ""});
    first.Put(
        Key(1, 3), std::vector<std::uint8_t>(4, 3), {3, 10, "", ""});

    EXPECT_EQ(first.EntryCount(), 2u);
    EXPECT_EQ(first.SizeBytes(), 8u);
    EXPECT_EQ(second.SizeBytes(), 8u);
}

TEST(TileDiskCache, PersistsEncodedBytesAndHttpMetadata)
{
    const test::TempDirectory directory;
    const auto path = directory.Path() / "tiles.sqlite";
    {
        TileDiskCache cache(path, 1024);
        const std::vector<std::uint8_t> bytes{1, 2, 3, 4};
        cache.Put(
            Key(5, 7), bytes,
            {100, 200, "\"etag\"", "Wed, 01 Jan 2025 00:00:00 GMT"});
    }

    TileDiskCache reopened(path, 1024);
    const auto tile = reopened.Get(Key(5, 7));
    ASSERT_TRUE(tile.has_value());
    EXPECT_EQ(tile->bytes, (std::vector<std::uint8_t>{1, 2, 3, 4}));
    EXPECT_EQ(tile->metadata.storedAt, 100);
    EXPECT_EQ(tile->metadata.expiresAt, 200);
    EXPECT_EQ(tile->metadata.etag, "\"etag\"");
    EXPECT_EQ(tile->metadata.lastModified, "Wed, 01 Jan 2025 00:00:00 GMT");
}

TEST(TileDiskCache, EnforcesSizeLimitByLeastRecentAccess)
{
    const test::TempDirectory directory;
    TileDiskCache cache(directory.Path() / "tiles.sqlite", 8);
    const std::vector<std::uint8_t> bytes{1, 2, 3, 4};

    cache.Put(Key(1, 1), bytes, {1, 10, "", ""});
    cache.Put(Key(1, 2), bytes, {2, 10, "", ""});
    cache.Put(Key(1, 3), bytes, {3, 10, "", ""});

    EXPECT_EQ(cache.EntryCount(), 2u);
    EXPECT_EQ(cache.SizeBytes(), 8u);
    EXPECT_FALSE(cache.Get(Key(1, 1)).has_value());
    EXPECT_TRUE(cache.Get(Key(1, 2)).has_value());
    EXPECT_TRUE(cache.Get(Key(1, 3)).has_value());
}

TEST(TileDiskCache, ClearsAllEntries)
{
    const test::TempDirectory directory;
    TileDiskCache cache(directory.Path() / "tiles.sqlite", 1024);
    cache.Put(Key(1, 1), std::vector<std::uint8_t>{1}, {1, 10, "", ""});

    cache.Clear();

    EXPECT_EQ(cache.EntryCount(), 0u);
    EXPECT_EQ(cache.SizeBytes(), 0u);
}
