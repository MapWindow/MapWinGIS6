// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileCache.cpp
 * @brief Implements the in-memory LRU and SQLite tile caches.
 */
#include "mapwingis/tiles/TileCache.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <sqlite3.h>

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

        using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
        using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

        [[nodiscard]] std::string SqliteMessage(sqlite3* database, const std::string& operation)
        {
            const char* detail = database != nullptr ? sqlite3_errmsg(database) : nullptr;
            return detail != nullptr && detail[0] != '\0'
                       ? operation + ": " + detail
                       : operation;
        }

        [[nodiscard]] std::string ToUtf8(const std::filesystem::path& path)
        {
            const std::u8string text = path.u8string();
            return {reinterpret_cast<const char*>(text.data()), text.size()};
        }

    }

    class TileMemoryCache::Impl
    {
    public:
        explicit Impl(const std::size_t maximumBytes)
            : maximumBytes(maximumBytes)
        {
        }

        struct Entry
        {
            TileKey key;
            std::shared_ptr<const TileImage> image;
            std::size_t bytes = 0;
            std::int64_t expiresAt = 0;
        };

        using List = std::list<Entry>;

        std::size_t maximumBytes;
        std::size_t sizeBytes = 0;
        mutable std::mutex mutex;
        List entries;
        std::unordered_map<TileKey, typename List::iterator, TileKeyHash> index;
    };

    TileMemoryCache::TileMemoryCache(const std::size_t maximumBytes)
        : _impl(std::make_unique<Impl>(maximumBytes))
    {
    }

    TileMemoryCache::~TileMemoryCache() = default;

    std::shared_ptr<const TileImage> TileMemoryCache::Get(const TileKey& key)
    {
        const std::lock_guard lock(_impl->mutex);
        const auto position = _impl->index.find(key);
        if (position == _impl->index.end())
            return {};

        _impl->entries.splice(
            _impl->entries.begin(), _impl->entries, position->second);
        position->second = _impl->entries.begin();
        return position->second->image;
    }

    std::shared_ptr<const TileImage> TileMemoryCache::GetFresh(
        const TileKey& key, const std::int64_t now)
    {
        const auto entry = GetFreshEntry(key, now);
        return entry ? entry->image : nullptr;
    }

    std::optional<TileMemoryCacheEntry> TileMemoryCache::GetFreshEntry(
        const TileKey& key, const std::int64_t now)
    {
        const std::lock_guard lock(_impl->mutex);
        const auto position = _impl->index.find(key);
        if (position == _impl->index.end())
            return std::nullopt;
        if (position->second->expiresAt <= now)
        {
            _impl->sizeBytes -= position->second->bytes;
            _impl->entries.erase(position->second);
            _impl->index.erase(position);
            return std::nullopt;
        }

        _impl->entries.splice(
            _impl->entries.begin(), _impl->entries, position->second);
        position->second = _impl->entries.begin();
        return TileMemoryCacheEntry{
            position->second->image, position->second->expiresAt};
    }

    void TileMemoryCache::Put(
        const TileKey& key, const std::shared_ptr<const TileImage> image)
    {
        Put(key, image, std::numeric_limits<std::int64_t>::max());
    }

    void TileMemoryCache::Put(
        const TileKey& key, const std::shared_ptr<const TileImage> image,
        const std::int64_t expiresAt)
    {
        if (!image)
            throw InvalidArgument("Cannot cache a null tile image");
        const std::size_t bytes = image->ByteSize();

        const std::lock_guard lock(_impl->mutex);
        if (bytes > _impl->maximumBytes)
            return;

        const auto existing = _impl->index.find(key);
        if (existing != _impl->index.end())
        {
            _impl->sizeBytes -= existing->second->bytes;
            _impl->entries.erase(existing->second);
            _impl->index.erase(existing);
        }

        _impl->entries.push_front({key, image, bytes, expiresAt});
        _impl->index.emplace(key, _impl->entries.begin());
        _impl->sizeBytes += bytes;
        while (_impl->sizeBytes > _impl->maximumBytes && !_impl->entries.empty())
        {
            const auto oldest = std::prev(_impl->entries.end());
            _impl->sizeBytes -= oldest->bytes;
            _impl->index.erase(oldest->key);
            _impl->entries.pop_back();
        }
    }

    std::size_t TileMemoryCache::SizeBytes() const noexcept
    {
        const std::lock_guard lock(_impl->mutex);
        return _impl->sizeBytes;
    }

    std::size_t TileMemoryCache::EntryCount() const noexcept
    {
        const std::lock_guard lock(_impl->mutex);
        return _impl->index.size();
    }

    void TileMemoryCache::Clear() noexcept
    {
        const std::lock_guard lock(_impl->mutex);
        _impl->entries.clear();
        _impl->index.clear();
        _impl->sizeBytes = 0;
    }

    class TileDiskCache::Impl
    {
    public:
        Impl(const std::filesystem::path& path, const std::size_t maximumBytes)
            : maximumBytes(maximumBytes), database(nullptr, sqlite3_close)
        {
            if (path.empty())
                throw InvalidArgument("Tile disk cache path cannot be empty");
            if (!path.parent_path().empty())
                std::filesystem::create_directories(path.parent_path());

            sqlite3* raw = nullptr;
            const std::string pathText = ToUtf8(path);
            if (sqlite3_open_v2(
                    pathText.c_str(), &raw,
                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                    nullptr) != SQLITE_OK)
            {
                const std::string message = SqliteMessage(raw, "Cannot open tile cache");
                sqlite3_close(raw);
                throw OpenFailed(message);
            }
            database.reset(raw);

            Execute(
                "PRAGMA journal_mode=WAL;"
                "PRAGMA synchronous=NORMAL;"
                "PRAGMA busy_timeout=5000;"
                "CREATE TABLE IF NOT EXISTS tiles ("
                "provider TEXT NOT NULL,"
                "matrix_level INTEGER NOT NULL,"
                "column_index INTEGER NOT NULL,"
                "row_index INTEGER NOT NULL,"
                "bytes BLOB NOT NULL,"
                "byte_count INTEGER NOT NULL,"
                "stored_at INTEGER NOT NULL,"
                "expires_at INTEGER NOT NULL,"
                "etag TEXT NOT NULL,"
                "last_modified TEXT NOT NULL,"
                "last_access INTEGER NOT NULL,"
                "PRIMARY KEY(provider, matrix_level, column_index, row_index)"
                ");"
                "CREATE INDEX IF NOT EXISTS tiles_last_access ON tiles(last_access);"
                "CREATE TABLE IF NOT EXISTS cache_state ("
                "id INTEGER PRIMARY KEY CHECK(id=1),"
                "size_bytes INTEGER NOT NULL,"
                "last_access INTEGER NOT NULL"
                ");");

            Execute("BEGIN IMMEDIATE;");
            try
            {
                InitializeState();
                RefreshState();
                EnforceSizeLimit();
                PersistState();
                Execute("COMMIT;");
            }
            catch (...)
            {
                Execute("ROLLBACK;");
                throw;
            }
        }

        void Execute(const char* sql)
        {
            char* error = nullptr;
            const int result = sqlite3_exec(database.get(), sql, nullptr, nullptr, &error);
            const std::unique_ptr<char, decltype(&sqlite3_free)> ownedError(error, sqlite3_free);
            if (result != SQLITE_OK)
                throw CoreError("Tile cache schema operation failed: " +
                                std::string(ownedError ? ownedError.get() : sqlite3_errmsg(database.get())));
        }

        [[nodiscard]] Statement Prepare(const char* sql) const
        {
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(database.get(), sql, -1, &raw, nullptr) != SQLITE_OK)
                throw CoreError(SqliteMessage(database.get(), "Cannot prepare tile cache statement"));
            return {raw, sqlite3_finalize};
        }

        void InitializeState()
        {
            auto existing = Prepare(
                "SELECT 1 FROM cache_state WHERE id=1;");
            const int existingStep = sqlite3_step(existing.get());
            if (existingStep == SQLITE_ROW)
                return;
            if (existingStep != SQLITE_DONE)
                throw CoreError(SqliteMessage(
                    database.get(), "Cannot initialize tile cache state"));

            auto totals = Prepare(
                "SELECT COALESCE(SUM(byte_count), 0), "
                "COALESCE(MAX(last_access), 0) FROM tiles;");
            if (sqlite3_step(totals.get()) != SQLITE_ROW)
                throw CoreError(SqliteMessage(
                    database.get(), "Cannot initialize tile cache totals"));
            auto insert = Prepare(
                "INSERT INTO cache_state(id,size_bytes,last_access) "
                "VALUES(1,?1,?2);");
            sqlite3_bind_int64(insert.get(), 1, sqlite3_column_int64(totals.get(), 0));
            sqlite3_bind_int64(insert.get(), 2, sqlite3_column_int64(totals.get(), 1));
            if (sqlite3_step(insert.get()) != SQLITE_DONE)
                throw CoreError(SqliteMessage(
                    database.get(), "Cannot persist tile cache state"));
        }

        void RefreshState()
        {
            auto statement = Prepare(
                "SELECT size_bytes, last_access FROM cache_state WHERE id=1;");
            if (sqlite3_step(statement.get()) != SQLITE_ROW)
                throw CoreError(SqliteMessage(
                    database.get(), "Cannot refresh tile cache state"));
            const auto storedBytes = sqlite3_column_int64(statement.get(), 0);
            if (storedBytes < 0 ||
                static_cast<std::uint64_t>(storedBytes) >
                    std::numeric_limits<std::size_t>::max())
            {
                throw CoreError("Tile cache size is out of range");
            }
            sizeBytes = static_cast<std::size_t>(storedBytes);
            lastAccess = std::max<std::int64_t>({
                lastAccess,
                sqlite3_column_int64(statement.get(), 1),
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count()});
        }

        void PersistState()
        {
            auto statement = Prepare(
                "UPDATE cache_state SET size_bytes=?1,last_access=?2 "
                "WHERE id=1;");
            if (sizeBytes >
                static_cast<std::size_t>(
                    std::numeric_limits<std::int64_t>::max()))
            {
                throw CoreError("Tile cache size is out of range");
            }
            sqlite3_bind_int64(
                statement.get(), 1, static_cast<std::int64_t>(sizeBytes));
            sqlite3_bind_int64(statement.get(), 2, lastAccess);
            if (sqlite3_step(statement.get()) != SQLITE_DONE ||
                sqlite3_changes(database.get()) != 1)
            {
                throw CoreError(SqliteMessage(
                    database.get(), "Cannot persist tile cache state"));
            }
        }

        void EnforceSizeLimit()
        {
            while (sizeBytes > maximumBytes)
            {
                auto oldest = Prepare(
                    "SELECT rowid, byte_count FROM tiles "
                    "ORDER BY last_access, rowid LIMIT 1;");
                if (sqlite3_step(oldest.get()) != SQLITE_ROW)
                    throw CoreError("Tile cache limit state is inconsistent");
                const auto rowId = sqlite3_column_int64(oldest.get(), 0);
                const auto byteCount = sqlite3_column_int64(oldest.get(), 1);
                if (byteCount < 0 || static_cast<std::size_t>(byteCount) > sizeBytes)
                    throw CoreError("Tile cache entry size is invalid");

                auto remove = Prepare("DELETE FROM tiles WHERE rowid=?1;");
                sqlite3_bind_int64(remove.get(), 1, rowId);
                if (sqlite3_step(remove.get()) != SQLITE_DONE)
                    throw CoreError(SqliteMessage(
                        database.get(), "Cannot evict tile cache entry"));
                sizeBytes -= static_cast<std::size_t>(byteCount);
            }
        }

        [[nodiscard]] std::int64_t NextAccess()
        {
            if (lastAccess == std::numeric_limits<std::int64_t>::max())
                throw CoreError("Tile cache access order overflowed");
            return ++lastAccess;
        }

        std::size_t maximumBytes;
        std::size_t sizeBytes = 0;
        std::int64_t lastAccess = 0;
        mutable std::mutex mutex;
        Database database;
    };

    TileDiskCache::TileDiskCache(
        const std::filesystem::path& path, const std::size_t maximumBytes)
        : _impl(std::make_unique<Impl>(path, maximumBytes))
    {
    }

    TileDiskCache::~TileDiskCache() = default;

    std::optional<EncodedTile> TileDiskCache::Get(const TileKey& key)
    {
        const std::lock_guard lock(_impl->mutex);
        _impl->Execute("BEGIN IMMEDIATE;");
        try
        {
            EncodedTile tile;
            {
                auto statement = _impl->Prepare(
                    "SELECT bytes, stored_at, expires_at, etag, last_modified "
                    "FROM tiles WHERE provider=?1 AND matrix_level=?2 "
                    "AND column_index=?3 AND row_index=?4;");
                sqlite3_bind_text(
                    statement.get(), 1, key.providerId.c_str(), -1,
                    SQLITE_TRANSIENT);
                sqlite3_bind_int(
                    statement.get(), 2, key.coordinate.matrixLevel);
                sqlite3_bind_int64(
                    statement.get(), 3, key.coordinate.column);
                sqlite3_bind_int64(
                    statement.get(), 4, key.coordinate.row);

                const int step = sqlite3_step(statement.get());
                if (step == SQLITE_DONE)
                {
                    _impl->RefreshState();
                    _impl->Execute("COMMIT;");
                    return std::nullopt;
                }
                if (step != SQLITE_ROW)
                    throw CoreError(SqliteMessage(
                        _impl->database.get(), "Cannot read tile cache"));

                const int byteCount = sqlite3_column_bytes(statement.get(), 0);
                const auto* bytes = static_cast<const std::uint8_t*>(
                    sqlite3_column_blob(statement.get(), 0));
                if (byteCount <= 0 || bytes == nullptr)
                    throw CoreError("Tile cache returned invalid image bytes");

                tile.bytes.assign(bytes, bytes + byteCount);
                tile.metadata.storedAt =
                    sqlite3_column_int64(statement.get(), 1);
                tile.metadata.expiresAt =
                    sqlite3_column_int64(statement.get(), 2);
                tile.metadata.etag = reinterpret_cast<const char*>(
                    sqlite3_column_text(statement.get(), 3));
                tile.metadata.lastModified = reinterpret_cast<const char*>(
                    sqlite3_column_text(statement.get(), 4));
            }

            _impl->RefreshState();
            auto touch = _impl->Prepare(
                "UPDATE tiles SET last_access=?1 WHERE provider=?2 "
                "AND matrix_level=?3 AND column_index=?4 AND row_index=?5;");
            sqlite3_bind_int64(touch.get(), 1, _impl->NextAccess());
            sqlite3_bind_text(
                touch.get(), 2, key.providerId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(touch.get(), 3, key.coordinate.matrixLevel);
            sqlite3_bind_int64(touch.get(), 4, key.coordinate.column);
            sqlite3_bind_int64(touch.get(), 5, key.coordinate.row);
            if (sqlite3_step(touch.get()) != SQLITE_DONE)
                throw CoreError(SqliteMessage(
                    _impl->database.get(),
                    "Cannot update tile cache access"));
            _impl->PersistState();
            _impl->Execute("COMMIT;");
            return tile;
        }
        catch (...)
        {
            _impl->Execute("ROLLBACK;");
            throw;
        }
    }

    void TileDiskCache::Put(
        const TileKey& key, const std::span<const std::uint8_t> bytes,
        const TileCacheMetadata& metadata)
    {
        if (bytes.empty())
            throw InvalidArgument("Cannot cache an empty encoded tile");

        const std::lock_guard lock(_impl->mutex);
        if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            throw InvalidArgument("Encoded tile is too large for SQLite");
        if (bytes.size() > _impl->maximumBytes)
            return;

        const std::size_t sizeBefore = _impl->sizeBytes;
        _impl->Execute("BEGIN IMMEDIATE;");
        try
        {
            _impl->RefreshState();
            std::size_t previousBytes = 0;
            {
                auto existing = _impl->Prepare(
                    "SELECT byte_count FROM tiles WHERE provider=?1 "
                    "AND matrix_level=?2 AND column_index=?3 AND row_index=?4;");
                sqlite3_bind_text(
                    existing.get(), 1, key.providerId.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(existing.get(), 2, key.coordinate.matrixLevel);
                sqlite3_bind_int64(existing.get(), 3, key.coordinate.column);
                sqlite3_bind_int64(existing.get(), 4, key.coordinate.row);
                const int existingStep = sqlite3_step(existing.get());
                if (existingStep == SQLITE_ROW)
                {
                    const auto value = sqlite3_column_int64(existing.get(), 0);
                    if (value < 0)
                        throw CoreError("Tile cache entry size is invalid");
                    previousBytes = static_cast<std::size_t>(value);
                }
                else if (existingStep != SQLITE_DONE)
                {
                    throw CoreError(SqliteMessage(
                        _impl->database.get(), "Cannot inspect tile cache entry"));
                }
            }

            auto statement = _impl->Prepare(
                "INSERT INTO tiles("
                "provider,matrix_level,column_index,row_index,bytes,byte_count,"
                "stored_at,expires_at,etag,last_modified,last_access)"
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11) "
                "ON CONFLICT(provider,matrix_level,column_index,row_index) DO UPDATE SET "
                "bytes=excluded.bytes,byte_count=excluded.byte_count,"
                "stored_at=excluded.stored_at,expires_at=excluded.expires_at,"
                "etag=excluded.etag,last_modified=excluded.last_modified,"
                "last_access=excluded.last_access;");
            sqlite3_bind_text(
                statement.get(), 1, key.providerId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(statement.get(), 2, key.coordinate.matrixLevel);
            sqlite3_bind_int64(statement.get(), 3, key.coordinate.column);
            sqlite3_bind_int64(statement.get(), 4, key.coordinate.row);
            sqlite3_bind_blob(
                statement.get(), 5, bytes.data(),
                static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(statement.get(), 6, static_cast<std::int64_t>(bytes.size()));
            sqlite3_bind_int64(statement.get(), 7, metadata.storedAt);
            sqlite3_bind_int64(statement.get(), 8, metadata.expiresAt);
            sqlite3_bind_text(
                statement.get(), 9, metadata.etag.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                statement.get(), 10, metadata.lastModified.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(statement.get(), 11, _impl->NextAccess());
            if (sqlite3_step(statement.get()) != SQLITE_DONE)
                throw CoreError(SqliteMessage(_impl->database.get(), "Cannot write tile cache"));
            if (previousBytes > _impl->sizeBytes)
                throw CoreError("Tile cache size is inconsistent");
            _impl->sizeBytes = _impl->sizeBytes - previousBytes + bytes.size();
            _impl->EnforceSizeLimit();
            _impl->PersistState();
            _impl->Execute("COMMIT;");
        }
        catch (...)
        {
            _impl->sizeBytes = sizeBefore;
            _impl->Execute("ROLLBACK;");
            throw;
        }
    }

    void TileDiskCache::Remove(const TileKey& key)
    {
        const std::lock_guard lock(_impl->mutex);
        const std::size_t sizeBefore = _impl->sizeBytes;
        _impl->Execute("BEGIN IMMEDIATE;");
        try
        {
            _impl->RefreshState();
            auto existing = _impl->Prepare(
                "SELECT byte_count FROM tiles WHERE provider=?1 "
                "AND matrix_level=?2 AND column_index=?3 AND row_index=?4;");
            sqlite3_bind_text(
                existing.get(), 1, key.providerId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(existing.get(), 2, key.coordinate.matrixLevel);
            sqlite3_bind_int64(existing.get(), 3, key.coordinate.column);
            sqlite3_bind_int64(existing.get(), 4, key.coordinate.row);
            const int existingStep = sqlite3_step(existing.get());
            std::size_t removedBytes = 0;
            if (existingStep == SQLITE_ROW)
            {
                const auto value = sqlite3_column_int64(existing.get(), 0);
                if (value < 0)
                    throw CoreError("Tile cache entry size is invalid");
                removedBytes = static_cast<std::size_t>(value);
            }
            else if (existingStep != SQLITE_DONE)
            {
                throw CoreError(SqliteMessage(
                    _impl->database.get(), "Cannot inspect tile cache entry"));
            }

            auto statement = _impl->Prepare(
                "DELETE FROM tiles WHERE provider=?1 AND matrix_level=?2 "
                "AND column_index=?3 AND row_index=?4;");
            sqlite3_bind_text(
                statement.get(), 1, key.providerId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(statement.get(), 2, key.coordinate.matrixLevel);
            sqlite3_bind_int64(statement.get(), 3, key.coordinate.column);
            sqlite3_bind_int64(statement.get(), 4, key.coordinate.row);
            if (sqlite3_step(statement.get()) != SQLITE_DONE)
                throw CoreError(SqliteMessage(
                    _impl->database.get(), "Cannot remove tile cache entry"));
            if (removedBytes > _impl->sizeBytes)
                throw CoreError("Tile cache size is inconsistent");
            _impl->sizeBytes -= removedBytes;
            _impl->PersistState();
            _impl->Execute("COMMIT;");
        }
        catch (...)
        {
            _impl->sizeBytes = sizeBefore;
            _impl->Execute("ROLLBACK;");
            throw;
        }
    }

    std::size_t TileDiskCache::SizeBytes() const
    {
        const std::lock_guard lock(_impl->mutex);
        _impl->RefreshState();
        return _impl->sizeBytes;
    }

    std::size_t TileDiskCache::EntryCount() const
    {
        const std::lock_guard lock(_impl->mutex);
        auto statement = _impl->Prepare("SELECT COUNT(*) FROM tiles;");
        if (sqlite3_step(statement.get()) != SQLITE_ROW)
            throw CoreError(SqliteMessage(_impl->database.get(), "Cannot count tile cache"));
        return static_cast<std::size_t>(sqlite3_column_int64(statement.get(), 0));
    }

    void TileDiskCache::Clear()
    {
        const std::lock_guard lock(_impl->mutex);
        _impl->Execute("BEGIN IMMEDIATE;");
        try
        {
            _impl->RefreshState();
            _impl->Execute("DELETE FROM tiles;");
            _impl->sizeBytes = 0;
            _impl->PersistState();
            _impl->Execute("COMMIT;");
        }
        catch (...)
        {
            _impl->Execute("ROLLBACK;");
            throw;
        }
    }

    void TileDiskCache::EnforceSizeLimit()
    {
        const std::lock_guard lock(_impl->mutex);
        _impl->Execute("BEGIN IMMEDIATE;");
        try
        {
            _impl->RefreshState();
            _impl->EnforceSizeLimit();
            _impl->PersistState();
            _impl->Execute("COMMIT;");
        }
        catch (...)
        {
            _impl->Execute("ROLLBACK;");
            throw;
        }
    }
}
