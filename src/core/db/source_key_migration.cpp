#include "core/db/source_key_migration.h"

#include "core/db/source_key.h"

#include <algorithm>
#include <filesystem>
#include <sqlite3.h>
#include <unordered_map>

namespace kforge::storage
{

namespace
{

using Kind = util::Error::Kind;

util::Error sqlite_error(sqlite3* db, const char* context)
{
    const int ext = db ? sqlite3_extended_errcode(db) : SQLITE_ERROR;
    const char* msg = db ? sqlite3_errmsg(db) : "no database connection";
    return util::Error::make_with_sqlite_code<Kind::DbError>(
        std::string(context) + ": " + (msg ? msg : "unknown"), ext);
}

struct Row
{
    std::string id;
    std::string path;
};

util::Result<std::vector<Row>> read_rows(sqlite3* db, const char* sql)
{
    std::vector<Row> rows;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(sqlite_error(db, "source_key backfill prepare"));
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        const auto* id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const auto* path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        rows.push_back({id ? id : "", path ? path : ""});
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(sqlite_error(db, "source_key backfill step"));
    return rows;
}

util::Result<void> set_text_column(sqlite3* db, const char* sql, const std::string& value,
                                   const std::string& id)
{
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(sqlite_error(db, "source_key update prepare"));
    const int b1 = sqlite3_bind_text(stmt, 1, value.c_str(), static_cast<int>(value.size()),
                                     SQLITE_TRANSIENT);
    const int b2 =
        sqlite3_bind_text(stmt, 2, id.c_str(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
    if (b1 != SQLITE_OK || b2 != SQLITE_OK)
    {
        auto err = sqlite_error(db, "source_key update bind");
        sqlite3_finalize(stmt);
        return std::unexpected(std::move(err));
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(sqlite_error(db, "source_key update step"));
    return {};
}

/// 同一来源键只允许一行落键；多行一律保持 NULL 并记录冲突。
/// 任意 SQL 失败立即返回错误，绝不静默归入 unresolved。
util::Result<void> assign_unique_keys(sqlite3* db, const std::vector<Row>& rows,
                                      const char* update_sql, const char* label, int& keyed,
                                      int& unresolved, std::vector<std::string>& conflicts)
{
    std::unordered_map<std::string, std::vector<std::string>> by_key;
    for (const auto& row : rows)
    {
        const auto decoded = try_path_from_utf8(row.path);
        if (!decoded || decoded->empty())
        {
            unresolved++;
            continue;
        }
        auto key = existing_source_key(*decoded);
        if (key.empty())
        {
            unresolved++;
            continue;
        }
        by_key[key].push_back(row.id);
    }

    // 确定性顺序：冲突报告与写入顺序稳定
    std::vector<std::string> ordered_keys;
    ordered_keys.reserve(by_key.size());
    for (const auto& [k, _] : by_key)
        ordered_keys.push_back(k);
    std::sort(ordered_keys.begin(), ordered_keys.end());

    for (const auto& key : ordered_keys)
    {
        const auto& ids = by_key[key];
        if (ids.size() > 1)
        {
            conflicts.push_back(std::string(label) + " 同一来源 " + key + " 对应 " +
                                std::to_string(ids.size()) + " 行，全部保持未绑定");
            continue;
        }
        if (auto updated = set_text_column(db, update_sql, key, ids.front()); !updated)
            return std::unexpected(updated.error());
        keyed++;
    }
    return {};
}

}  // namespace

util::Result<SourceKeyBackfill> backfill_source_keys(sqlite3* db)
{
    // 事务由调用方持有：加列、建索引、回填、记录版本要在同一个迁移事务里
    SourceKeyBackfill report;

    auto lib_rows =
        read_rows(db, "SELECT id, file_path FROM libraries WHERE file_path <> ''");
    if (!lib_rows)
        return std::unexpected(lib_rows.error());
    if (auto done = assign_unique_keys(db, *lib_rows,
                                       "UPDATE libraries SET source_key=?1 WHERE id=?2",
                                       "libraries", report.libraries_keyed,
                                       report.libraries_unresolved, report.conflicts);
        !done)
        return std::unexpected(done.error());

    auto fp_rows = read_rows(
        db, "SELECT id, library_path FROM footprints WHERE library_path <> ''");
    if (!fp_rows)
        return std::unexpected(fp_rows.error());
    if (auto done = assign_unique_keys(db, *fp_rows,
                                       "UPDATE footprints SET source_key=?1 WHERE id=?2",
                                       "footprints", report.footprints_keyed,
                                       report.footprints_unresolved, report.conflicts);
        !done)
        return std::unexpected(done.error());

    // 封装库名（父目录名，如 "Pkg.pretty" → "Pkg"）——解析 "Pkg:Name" 引用要用，统一 UTF-8
    auto name_rows = read_rows(
        db, "SELECT id, library_path FROM footprints WHERE library_path <> '' AND "
            "COALESCE(footprint_lib_name, '') = ''");
    if (!name_rows)
        return std::unexpected(name_rows.error());
    for (const auto& row : *name_rows)
    {
        const auto decoded = try_path_from_utf8(row.path);
        if (!decoded)
            continue;
        if (path_to_utf8(decoded->extension()) != ".kicad_mod")
            continue;
        const std::string lib_name = path_to_utf8(decoded->parent_path().stem());
        if (auto updated = set_text_column(
                db, "UPDATE footprints SET footprint_lib_name=?1 WHERE id=?2", lib_name, row.id);
            !updated)
            return std::unexpected(updated.error());
    }

    return report;
}

}  // namespace kforge::storage
