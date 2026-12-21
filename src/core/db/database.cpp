#include "core/db/database.h"
#include "core/db/source_key.h"
#include "core/db/source_key_migration.h"
#include "platform/kicad_detect.h"
#include "util/logger.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace kforge::storage
{
using Kind = util::Error::Kind;
namespace fs = std::filesystem;

namespace
{

util::Error make_sqlite_error(sqlite3* db, const std::string& prefix, int fallback_rc = SQLITE_ERROR)
{
    const int ext = db ? sqlite3_extended_errcode(db) : fallback_rc;
    const char* msg = db ? sqlite3_errmsg(db) : "no connection";
    return util::Error::make_with_sqlite_code<Kind::DbError>(
        prefix + ": " + (msg ? msg : "unknown"), ext);
}

std::string to_lower_ascii(std::string value)
{
    for (char& c : value)
    {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

/// 构造 SQLite URI（供只读 immutable 预检在遇到 SQLITE_READONLY_ROLLBACK 时零写入校验归属）。
std::string make_immutable_file_uri(const fs::path& abs_path)
{
    const auto u8 = abs_path.generic_u8string();
    std::string raw(reinterpret_cast<const char*>(u8.data()), u8.size());
    std::string encoded;
    encoded.reserve(raw.size() + 32);
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : raw)
    {
        if (c <= 0x20 || c >= 0x7F || c == '%' || c == '?' || c == '#' || c == '"')
        {
            encoded += '%';
            encoded += kHex[c >> 4];
            encoded += kHex[c & 0x0F];
        }
        else
        {
            encoded += static_cast<char>(c);
        }
    }
    if (encoded.rfind("//", 0) == 0)
        return "file:" + encoded + "?immutable=1";
    if (!encoded.empty() && encoded.front() == '/')
        return "file://" + encoded + "?immutable=1";
    return "file:///" + encoded + "?immutable=1";
}

util::Result<void> exec_checked(sqlite3* db, const char* sql, const char* context)
{
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK)
    {
        const int ext = sqlite3_extended_errcode(db);
        std::string msg = std::string(context) + ": " + (err ? err : sqlite3_errmsg(db));
        sqlite3_free(err);
        return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(std::move(msg), ext));
    }
    return {};
}

util::Result<int> query_pragma_int(sqlite3* db, const char* pragma_sql, const char* context)
{
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, pragma_sql, -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, context));
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW)
    {
        auto err = make_sqlite_error(db, context);
        sqlite3_finalize(stmt);
        return std::unexpected(std::move(err));
    }
    const int val = sqlite3_column_int(stmt, 0);
    const int done_rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (done_rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, context));
    return val;
}

util::Result<std::string> query_pragma_text(sqlite3* db, const char* pragma_sql, const char* context)
{
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, pragma_sql, -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, context));
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW)
    {
        auto err = make_sqlite_error(db, context);
        sqlite3_finalize(stmt);
        return std::unexpected(std::move(err));
    }
    const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    std::string value = txt ? txt : "";
    const int done_rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (done_rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, context));
    return value;
}

struct ColumnInfo
{
    std::string name;
    std::string type;
    bool notnull = false;
    bool has_default = false;
    std::string dflt_value;
};

util::Result<std::vector<ColumnInfo>> read_table_columns(sqlite3* db, const char* table)
{
    char* sql = sqlite3_mprintf("PRAGMA table_info(\"%w\")", table);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        auto err = make_sqlite_error(db, std::string("table_info(") + table + ")");
        sqlite3_free(sql);
        return std::unexpected(std::move(err));
    }
    sqlite3_free(sql);
    std::vector<ColumnInfo> cols;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        ColumnInfo info;
        const auto* n = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const auto* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        info.name = n ? n : "";
        info.type = t ? t : "";
        info.notnull = sqlite3_column_int(stmt, 3) != 0;
        if (sqlite3_column_type(stmt, 4) != SQLITE_NULL)
        {
            info.has_default = true;
            const auto* d = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
            info.dflt_value = d ? d : "";
        }
        cols.push_back(std::move(info));
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, std::string("table_info step(") + table + ")"));
    return cols;
}

const ColumnInfo* find_column(const std::vector<ColumnInfo>& cols, std::string_view name)
{
    for (const auto& c : cols)
        if (c.name == name)
            return &c;
    return nullptr;
}

struct ForeignKeyInfo
{
    std::string table;
    std::string from;
    std::string to;
    std::string on_delete;
};

util::Result<std::vector<ForeignKeyInfo>> read_foreign_keys(sqlite3* db, const char* table)
{
    char* sql = sqlite3_mprintf("PRAGMA foreign_key_list(\"%w\")", table);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        auto err = make_sqlite_error(db, std::string("foreign_key_list(") + table + ")");
        sqlite3_free(sql);
        return std::unexpected(std::move(err));
    }
    sqlite3_free(sql);
    std::vector<ForeignKeyInfo> fks;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        ForeignKeyInfo fk;
        const auto* tbl = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        const auto* from = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        const auto* to = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        const auto* on_del = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
        fk.table = tbl ? tbl : "";
        fk.from = from ? from : "";
        fk.to = to ? to : "";
        fk.on_delete = on_del ? on_del : "";
        fks.push_back(std::move(fk));
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(
            make_sqlite_error(db, std::string("foreign_key_list step(") + table + ")"));
    return fks;
}

bool has_foreign_key(const std::vector<ForeignKeyInfo>& fks, std::string_view from,
                     std::string_view ref_table, std::string_view ref_col,
                     std::string_view expected_on_delete = "")
{
    for (const auto& fk : fks)
    {
        if (fk.from == from && fk.table == ref_table && fk.to == ref_col)
        {
            if (expected_on_delete.empty() ||
                to_lower_ascii(fk.on_delete) == to_lower_ascii(std::string(expected_on_delete)))
                return true;
        }
    }
    return false;
}

struct UserSchemaObject
{
    std::string type;
    std::string name;
    std::string tbl_name;
    std::string sql;
};

util::Result<std::vector<UserSchemaObject>> read_user_objects(sqlite3* db)
{
    std::vector<UserSchemaObject> objects;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "SELECT type, name, tbl_name, sql FROM sqlite_master WHERE lower(name) NOT GLOB 'sqlite_*'",
            -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "Inspect sqlite_master objects"));
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        auto col = [&](int idx) -> std::string
        {
            const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
            return p ? p : "";
        };
        objects.push_back(UserSchemaObject{col(0), col(1), col(2), col(3)});
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Inspect sqlite_master objects step"));
    return objects;
}

util::Result<std::set<std::string>> read_user_tables(sqlite3* db)
{
    std::set<std::string> tables;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT name FROM sqlite_master WHERE type='table' AND lower(name) NOT GLOB 'sqlite_*'",
            -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "Inspect sqlite_master tables"));
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (name)
            tables.insert(name);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Inspect sqlite_master tables step"));
    return tables;
}

/// 将 CREATE UNIQUE INDEX ... WHERE <predicate> 的完整 WHERE 谓词切分为带类别的规范 token 序列：
/// - 跳过空白、-- 行注释与 /* ... */ 块注释；
/// - 保留每个 token 的类别（未引用关键字/标识符、引用标识符、字符串字面量、标点），
///   绝不把 `[null]`/`"null"`/`` `null` `` 误当成关键字 NULL；
/// - 仅在索引列列表闭合右括号之后定位未引用的 WHERE 关键字；
/// - 仅左侧列名允许未引用或合法引用，IS/NOT/NULL/NOTNULL 必须全部是未引用关键字，
///   且整个谓词精确等价于 `<col> IS NOT NULL` 或 `<col> NOTNULL`。
bool partial_index_where_matches_not_null(std::string_view ddl, std::string_view expected_col)
{
    struct SqlToken
    {
        enum class Kind : std::uint8_t
        {
            Unquoted,
            QuotedIdent,
            StringLiteral,
            Punct,
        };
        Kind kind;
        std::string text;
    };

    std::vector<SqlToken> tokens;
    std::size_t i = 0;
    while (i < ddl.size())
    {
        const unsigned char ch = static_cast<unsigned char>(ddl[i]);
        if (std::isspace(ch))
        {
            ++i;
            continue;
        }
        if (i + 1 < ddl.size() && ddl[i] == '-' && ddl[i + 1] == '-')
        {
            i += 2;
            while (i < ddl.size() && ddl[i] != '\n')
                ++i;
            continue;
        }
        if (i + 1 < ddl.size() && ddl[i] == '/' && ddl[i + 1] == '*')
        {
            i += 2;
            while (i + 1 < ddl.size() && !(ddl[i] == '*' && ddl[i + 1] == '/'))
                ++i;
            if (i + 1 < ddl.size())
                i += 2;
            continue;
        }
        if (ddl[i] == '(' || ddl[i] == ')' || ddl[i] == ';' || ddl[i] == ',')
        {
            tokens.push_back(SqlToken{SqlToken::Kind::Punct, std::string(1, ddl[i])});
            ++i;
            continue;
        }
        if (ddl[i] == '"' || ddl[i] == '`' || ddl[i] == '\'')
        {
            const char quote = ddl[i++];
            std::string ident;
            bool closed = false;
            while (i < ddl.size())
            {
                if (ddl[i] == quote)
                {
                    if (i + 1 < ddl.size() && ddl[i + 1] == quote)
                    {
                        ident.push_back(quote);
                        i += 2;
                        continue;
                    }
                    ++i;
                    closed = true;
                    break;
                }
                ident.push_back(ddl[i++]);
            }
            if (!closed)
                return false;
            if (quote == '\'')
                tokens.push_back(SqlToken{SqlToken::Kind::StringLiteral, std::move(ident)});
            else
                tokens.push_back(SqlToken{SqlToken::Kind::QuotedIdent, to_lower_ascii(ident)});
            continue;
        }
        if (ddl[i] == '[')
        {
            ++i;
            std::string ident;
            while (i < ddl.size() && ddl[i] != ']')
                ident.push_back(ddl[i++]);
            if (i >= ddl.size() || ddl[i] != ']')
                return false;
            ++i;
            tokens.push_back(SqlToken{SqlToken::Kind::QuotedIdent, to_lower_ascii(ident)});
            continue;
        }
        if (std::isalnum(ch) || ddl[i] == '_')
        {
            std::size_t start = i;
            while (i < ddl.size() &&
                   (std::isalnum(static_cast<unsigned char>(ddl[i])) || ddl[i] == '_'))
                ++i;
            tokens.push_back(SqlToken{SqlToken::Kind::Unquoted,
                                      to_lower_ascii(std::string(ddl.substr(start, i - start)))});
            continue;
        }
        // 其他运算符/标点单独记作 Punct token，保证 AND 0 / != / = 等不会被忽略
        tokens.push_back(SqlToken{SqlToken::Kind::Punct, std::string(1, ddl[i++])});
    }

    auto is_punct = [](const SqlToken& tok, std::string_view p)
    { return tok.kind == SqlToken::Kind::Punct && tok.text == p; };
    auto is_keyword = [](const SqlToken& tok, std::string_view kw)
    { return tok.kind == SqlToken::Kind::Unquoted && tok.text == kw; };
    auto is_col_ident = [](const SqlToken& tok, std::string_view col)
    {
        return (tok.kind == SqlToken::Kind::Unquoted || tok.kind == SqlToken::Kind::QuotedIdent) &&
               tok.text == col;
    };

    // 跳过 CREATE [UNIQUE] INDEX ... ON table (...) 直到列列表外层括号闭合
    std::size_t pos = 0;
    while (pos < tokens.size() && !is_punct(tokens[pos], "("))
        ++pos;
    if (pos >= tokens.size())
        return false;
    int depth = 0;
    while (pos < tokens.size())
    {
        if (is_punct(tokens[pos], "("))
            ++depth;
        else if (is_punct(tokens[pos], ")"))
        {
            --depth;
            if (depth == 0)
            {
                ++pos;
                break;
            }
        }
        ++pos;
    }
    if (depth != 0 || pos >= tokens.size() || !is_keyword(tokens[pos], "where"))
        return false;
    ++pos;

    std::vector<SqlToken> pred(tokens.begin() + static_cast<std::ptrdiff_t>(pos), tokens.end());
    while (!pred.empty() && is_punct(pred.back(), ";"))
        pred.pop_back();

    // 剥离包裹整个谓词的多余配对括号，例如 WHERE ((source_key IS NOT NULL))
    auto strip_outer_parens = [&](std::vector<SqlToken>& seq)
    {
        while (seq.size() >= 2 && is_punct(seq.front(), "(") && is_punct(seq.back(), ")"))
        {
            int d = 0;
            bool wraps_all = true;
            for (std::size_t k = 0; k + 1 < seq.size(); ++k)
            {
                if (is_punct(seq[k], "("))
                    ++d;
                else if (is_punct(seq[k], ")"))
                    --d;
                if (d == 0)
                {
                    wraps_all = false;
                    break;
                }
            }
            if (!wraps_all)
                break;
            seq.erase(seq.begin());
            seq.pop_back();
        }
    };
    strip_outer_parens(pred);

    // 也兼容单列带括号写法，例如 WHERE (source_key) IS NOT NULL
    if (pred.size() >= 3 && is_punct(pred[0], "("))
    {
        std::size_t close_idx = 0;
        int d = 0;
        for (std::size_t k = 0; k < pred.size(); ++k)
        {
            if (is_punct(pred[k], "("))
                ++d;
            else if (is_punct(pred[k], ")"))
            {
                --d;
                if (d == 0)
                {
                    close_idx = k;
                    break;
                }
            }
        }
        if (close_idx > 1)
        {
            std::vector<SqlToken> lhs(pred.begin(),
                                      pred.begin() + static_cast<std::ptrdiff_t>(close_idx + 1));
            strip_outer_parens(lhs);
            if (lhs.size() == 1)
            {
                std::vector<SqlToken> rebuilt;
                rebuilt.push_back(std::move(lhs[0]));
                rebuilt.insert(rebuilt.end(),
                               pred.begin() + static_cast<std::ptrdiff_t>(close_idx + 1),
                               pred.end());
                pred = std::move(rebuilt);
            }
        }
    }

    const std::string target_col = to_lower_ascii(std::string(expected_col));
    if (pred.size() == 4 && is_col_ident(pred[0], target_col) && is_keyword(pred[1], "is") &&
        is_keyword(pred[2], "not") && is_keyword(pred[3], "null"))
        return true;
    if (pred.size() == 2 && is_col_ident(pred[0], target_col) && is_keyword(pred[1], "notnull"))
        return true;
    return false;
}

struct XColumnInfo
{
    std::string name;
    int hidden = 0;  // 0=normal, 1=hidden, 2=virtual generated, 3=stored generated
};

util::Result<std::vector<XColumnInfo>> read_table_xcolumns(sqlite3* db, const char* table)
{
    char* sql = sqlite3_mprintf("PRAGMA table_xinfo(\"%w\")", table);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        auto err = make_sqlite_error(db, std::string("table_xinfo(") + table + ")");
        sqlite3_free(sql);
        return std::unexpected(std::move(err));
    }
    sqlite3_free(sql);

    std::vector<XColumnInfo> cols;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        XColumnInfo info;
        const auto* cname = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        info.name = cname ? cname : "";
        info.hidden = sqlite3_column_int(stmt, 6);
        cols.push_back(std::move(info));
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(
            make_sqlite_error(db, std::string("table_xinfo step(") + table + ")"));
    return cols;
}

util::Result<void> verify_partial_unique_index(sqlite3* db, const char* table,
                                               const char* index_name, const char* column_name)
{
    // 1. PRAGMA index_list(table) 核对 unique=1 且 partial=1
    char* list_sql = sqlite3_mprintf("PRAGMA index_list(\"%w\")", table);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, list_sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        auto err = make_sqlite_error(db, std::string("index_list(") + table + ")");
        sqlite3_free(list_sql);
        return std::unexpected(std::move(err));
    }
    sqlite3_free(list_sql);
    bool found = false;
    bool is_unique = false;
    bool is_partial = false;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (name && std::string_view(name) == index_name)
        {
            found = true;
            is_unique = (sqlite3_column_int(stmt, 2) == 1);
            is_partial = (sqlite3_column_int(stmt, 4) == 1);
            break;
        }
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW)
        return std::unexpected(make_sqlite_error(db, std::string("index_list step(") + table + ")"));
    if (!found || !is_unique || !is_partial)
        return std::unexpected(util::Error::make<Kind::DbError>(
            std::string("Index definition mismatch for ") + index_name + " on " + table +
            " (must be UNIQUE partial index)"));

    // 2. PRAGMA index_info(index_name) 核对仅包含目标单列
    char* info_sql = sqlite3_mprintf("PRAGMA index_info(\"%w\")", index_name);
    stmt = nullptr;
    if (sqlite3_prepare_v2(db, info_sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        auto err = make_sqlite_error(db, std::string("index_info(") + index_name + ")");
        sqlite3_free(info_sql);
        return std::unexpected(std::move(err));
    }
    sqlite3_free(info_sql);
    std::vector<std::string> cols;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        const auto* cname = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        cols.push_back(cname ? cname : "");
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(
            make_sqlite_error(db, std::string("index_info step(") + index_name + ")"));
    if (cols.size() != 1 || cols[0] != column_name)
        return std::unexpected(util::Error::make<Kind::DbError>(
            std::string("Index ") + index_name + " must index only column " + column_name));

    // 3. 核对 sqlite_master 中 partial WHERE 完整谓词严格等价于 WHERE source_key IS NOT NULL
    stmt = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT sql FROM sqlite_master WHERE type='index' AND tbl_name=?1 AND name=?2", -1,
            &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "Inspect index DDL"));
    if (sqlite3_bind_text(stmt, 1, table, -1, SQLITE_STATIC) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 2, index_name, -1, SQLITE_STATIC) != SQLITE_OK)
    {
        auto err = make_sqlite_error(db, "Inspect index DDL bind");
        sqlite3_finalize(stmt);
        return std::unexpected(std::move(err));
    }
    std::string ddl;
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
    {
        const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (txt)
            ddl = txt;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW)
        return std::unexpected(util::Error::make<Kind::DbError>(
            std::string("Missing sqlite_master DDL for index ") + index_name));
    if (!partial_index_where_matches_not_null(ddl, column_name))
    {
        return std::unexpected(util::Error::make<Kind::DbError>(
            std::string("Index ") + index_name + " has unexpected partial WHERE predicate: " + ddl));
    }
    return {};
}

util::Result<std::map<int, std::string>> read_schema_migrations(sqlite3* db)
{
    std::map<int, std::string> versions;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT version, name FROM schema_migrations", -1, &stmt, nullptr) !=
        SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "Read schema_migrations"));
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        const int v = sqlite3_column_int(stmt, 0);
        const auto* n = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        versions[v] = n ? n : "";
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Read schema_migrations step"));
    return versions;
}

struct ExpectedMigration
{
    int version;
    const char* name;
};

constexpr ExpectedMigration kExpectedMigrations[] = {
    {1, "001_initial.sql"},
    {2, "002_plugin_registry.sql"},
    {3, "003_drop_settings.sql"},
    {4, "004_component_libraries.sql"},
    {5, "005_source_key.sql"},
    {6, "006_data_revision_and_fk.sql"},
    {7, "007_drop_redundant_indexes.sql"},
};

// 旧库可能含同名自定义索引。只移除定义完全相符（非唯一、非部分、单列 ASC BINARY）
// 且确有同前导列替代索引的历史冗余索引，绝不误删同名自定义索引。
util::Result<void> drop_redundant_indexes(sqlite3* db)
{
    constexpr const char* candidates = R"SQL(
        WITH legacy(idx, tbl, col) AS (VALUES
            ('idx_models_3d_path', 'models_3d', 'file_path'),
            ('idx_sfl_symbol', 'symbol_footprint_links', 'symbol_id'),
            ('idx_fml_footprint', 'footprint_model_links', 'footprint_id'),
            ('idx_symbols_library', 'symbols', 'library_id'),
            ('idx_symbols_name', 'symbols', 'name')
        )
        SELECT l.idx FROM legacy AS l
        JOIN pragma_index_list(l.tbl) AS i ON i.name = l.idx
        JOIN pragma_index_xinfo(l.idx) AS x ON x.seqno = 0 AND x.name = l.col
        WHERE i."unique" = 0 AND i.partial = 0 AND x."desc" = 0 AND x.coll = 'BINARY'
          AND NOT EXISTS (SELECT 1 FROM pragma_index_xinfo(l.idx) WHERE key = 1 AND seqno > 0)
          AND EXISTS (
              SELECT 1 FROM pragma_index_list(l.tbl) AS alt
              JOIN pragma_index_xinfo(alt.name) AS a ON a.seqno = 0 AND a.name = l.col
              WHERE alt.name <> l.idx AND alt.partial = 0 AND a."desc" = 0 AND a.coll = 'BINARY'
          )
    )SQL";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, candidates, -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "Inspect legacy indexes"));

    std::vector<std::string> names;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (!name)
        {
            auto err = make_sqlite_error(db, "Read legacy index name");
            sqlite3_finalize(stmt);
            return std::unexpected(std::move(err));
        }
        names.emplace_back(name);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Read legacy indexes"));

    for (const auto& name : names)
    {
        const std::string sql = "DROP INDEX main." + name;
        if (auto r = exec_checked(db, sql.c_str(), "Drop redundant index"); !r)
            return r;
    }
    return {};
}

bool is_known_kforge_migration_entry(int version, std::string_view name)
{
    for (const auto& entry : kExpectedMigrations)
    {
        if (entry.version == version && name == entry.name)
            return true;
    }
    return false;
}

enum class ProbeClass
{
    Empty,
    KnownApp,
    Unknown,
};

util::Result<ProbeClass> classify_schema(sqlite3* db)
{
    // 检查 sqlite_master 中全部非内部对象（table/view/index/trigger），绝不可把仅含视图或触发器的未知库判为空库。
    auto objects = read_user_objects(db);
    if (!objects)
        return std::unexpected(objects.error());
    if (objects->empty())
        return ProbeClass::Empty;

    std::set<std::string> tables;
    for (const auto& obj : *objects)
    {
        if (obj.type == "table")
            tables.insert(obj.name);
    }
    if (tables.empty())
        return ProbeClass::Unknown;

    // 无论常规打开还是 776 热日志恢复前验证，均强制核验 KiCad_Forge 专有多表及核心列签名，
    // 禁止仅凭通用表名 schema_migrations 或 001_initial.sql 放行未知库。
    const bool has_core_tables = tables.contains("libraries") && tables.contains("symbols") &&
                                 tables.contains("footprints") && tables.contains("models_3d") &&
                                 tables.contains("symbol_footprint_links") &&
                                 tables.contains("footprint_model_links");
    if (!has_core_tables)
        return ProbeClass::Unknown;

    auto require_cols = [&](const char* table,
                            std::initializer_list<const char*> required) -> util::Result<bool>
    {
        auto cols = read_table_columns(db, table);
        if (!cols)
            return std::unexpected(cols.error());
        for (const char* col : required)
        {
            if (!find_column(*cols, col))
                return false;
        }
        return true;
    };

    auto lib_ok = require_cols("libraries", {"id", "name", "file_path"});
    if (!lib_ok) return std::unexpected(lib_ok.error());
    if (!*lib_ok) return ProbeClass::Unknown;

    auto sym_ok = require_cols("symbols", {"id", "library_id", "name", "lib_id", "footprint_ref",
                                           "reference_prefix", "component_type", "package_type",
                                           "properties_json"});
    if (!sym_ok) return std::unexpected(sym_ok.error());
    if (!*sym_ok) return ProbeClass::Unknown;

    auto fp_ok = require_cols("footprints",
                              {"id", "name", "library_path", "pad_count", "courtyard_w", "courtyard_h"});
    if (!fp_ok) return std::unexpected(fp_ok.error());
    if (!*fp_ok) return ProbeClass::Unknown;

    auto m3d_ok = require_cols("models_3d", {"id", "file_path", "format"});
    if (!m3d_ok) return std::unexpected(m3d_ok.error());
    if (!*m3d_ok) return ProbeClass::Unknown;

    auto sfl_ok =
        require_cols("symbol_footprint_links", {"id", "symbol_id", "footprint_id", "link_type"});
    if (!sfl_ok) return std::unexpected(sfl_ok.error());
    if (!*sfl_ok) return ProbeClass::Unknown;

    auto fml_ok =
        require_cols("footprint_model_links", {"id", "footprint_id", "model_id", "link_type"});
    if (!fml_ok) return std::unexpected(fml_ok.error());
    if (!*fml_ok) return ProbeClass::Unknown;

    if (tables.contains("schema_migrations"))
    {
        auto migs = read_schema_migrations(db);
        if (!migs)
            return std::unexpected(migs.error());
        if (migs->empty())
            return ProbeClass::Unknown;
        for (const auto& [ver, name] : *migs)
        {
            if (!is_known_kforge_migration_entry(ver, name))
                return ProbeClass::Unknown;
        }
    }

    if (tables.contains("kforge_data_revision"))
    {
        auto rev_ok = require_cols("kforge_data_revision", {"id", "revision"});
        if (!rev_ok) return std::unexpected(rev_ok.error());
        if (!*rev_ok) return ProbeClass::Unknown;
    }

    return ProbeClass::KnownApp;
}

/// 对已有文件在切换 WAL 或任何写操作前进行只读预检。
struct PreflightResult
{
    ProbeClass kind = ProbeClass::Unknown;
    bool needs_native_rollback_recovery = false;
};

util::Result<PreflightResult> preflight_existing_file(const fs::path& abs_path)
{
    std::error_code ec;
    const auto file_size = fs::file_size(abs_path, ec);
    if (ec)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Cannot inspect database file size: " + path_to_utf8(abs_path)));

    if (file_size > 0)
    {
        if (file_size < 100)
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Refusing to open non-SQLite or truncated file: " + path_to_utf8(abs_path)));
        std::ifstream in(abs_path, std::ios::binary);
        std::array<char, 16> header{};
        if (!in || !in.read(header.data(), static_cast<std::streamsize>(header.size())))
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Cannot read database header: " + path_to_utf8(abs_path)));
        static constexpr char kMagic[16] = "SQLite format 3";
        if (std::memcmp(header.data(), kMagic, 16) != 0)
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Refusing to open non-SQLite file: " + path_to_utf8(abs_path)));
    }

    const std::string utf8 = path_to_utf8(abs_path);
    sqlite3* probe = nullptr;
    int rc = sqlite3_open_v2(utf8.c_str(), &probe, SQLITE_OPEN_READONLY, nullptr);
    if (rc != SQLITE_OK)
    {
        auto err = make_sqlite_error(probe, "Read-only preflight open", rc);
        if (probe)
            sqlite3_close(probe);
        return std::unexpected(std::move(err));
    }
    sqlite3_busy_timeout(probe, 5000);
    auto classified = classify_schema(probe);
    sqlite3_close(probe);

    if (classified)
        return PreflightResult{*classified, false};

    // 只读预检遇 SQLITE_READONLY_ROLLBACK (776)：
    // 仅在零写入 immutable 只读检查确认是本应用库时，才允许读写打开交由 SQLite 原生恢复。
    if (classified.error().sqlite_extended_code() == SQLITE_READONLY_ROLLBACK)
    {
        const std::string uri = make_immutable_file_uri(abs_path);
        sqlite3* imm = nullptr;
        int imm_rc =
            sqlite3_open_v2(uri.c_str(), &imm, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
        if (imm_rc != SQLITE_OK)
        {
            if (imm)
                sqlite3_close(imm);
            return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                "Hot journal present and database ownership cannot be verified safely; preserving original files: " +
                    utf8,
                SQLITE_READONLY_ROLLBACK));
        }
        auto imm_class = classify_schema(imm);
        sqlite3_close(imm);
        if (imm_class && *imm_class == ProbeClass::KnownApp)
            return PreflightResult{ProbeClass::KnownApp, true};

        return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
            "Refusing to recover hot journal for unrecognized database; preserving original files: " +
                utf8,
            SQLITE_READONLY_ROLLBACK));
    }

    return std::unexpected(classified.error());
}

util::Result<void> check_foreign_keys_clean(sqlite3* db)
{
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA foreign_key_check", -1, &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "PRAGMA foreign_key_check prepare"));
    std::vector<std::string> violations;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        const auto* tbl = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const int64_t rowid = sqlite3_column_int64(stmt, 1);
        const auto* parent = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        if (violations.size() < 8)
        {
            violations.push_back(std::string(tbl ? tbl : "?") + "(rowid=" + std::to_string(rowid) +
                                 " -> " + (parent ? parent : "?") + ")");
        }
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "PRAGMA foreign_key_check step"));
    if (!violations.empty())
    {
        std::string detail;
        for (const auto& v : violations)
        {
            if (!detail.empty()) detail += ", ";
            detail += v;
        }
        return std::unexpected(util::Error::make<Kind::DbError>(
            "PRAGMA foreign_key_check reported violations: " + detail));
    }
    return {};
}

util::Result<int64_t> read_revision_row_strict(sqlite3* db)
{
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, revision FROM main.kforge_data_revision", -1, &stmt,
                           nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "Read kforge_data_revision"));
    int count = 0;
    int64_t rev = -1;
    bool valid = true;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        ++count;
        if (sqlite3_column_type(stmt, 0) != SQLITE_INTEGER || sqlite3_column_int64(stmt, 0) != 1 ||
            sqlite3_column_type(stmt, 1) != SQLITE_INTEGER)
        {
            valid = false;
            continue;
        }
        rev = sqlite3_column_int64(stmt, 1);
        if (rev < 0)
            valid = false;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Read kforge_data_revision step"));
    if (count != 1 || !valid || rev < 0)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "kforge_data_revision must contain exactly one valid non-negative integer row with id=1"));
    return rev;
}

/// 按已登记的历史迁移版本校验表、列、约束与版本登记完整性（禁止静默跳过缺失登记或结构损坏）。
util::Result<void> validate_registered_schema(sqlite3* db, const std::map<int, std::string>& migs)
{
    auto tables = read_user_tables(db);
    if (!tables)
        return std::unexpected(tables.error());

    auto require_table = [&](const char* name) -> util::Result<void>
    {
        if (!tables->contains(name))
            return std::unexpected(util::Error::make<Kind::DbError>(
                std::string("Registered schema missing required table: ") + name));
        return {};
    };
    auto require_column = [&](const char* table, const char* col) -> util::Result<void>
    {
        auto cols = read_table_columns(db, table);
        if (!cols)
            return std::unexpected(cols.error());
        if (!find_column(*cols, col))
            return std::unexpected(util::Error::make<Kind::DbError>(
                std::string("Registered schema missing required column: ") + table + "." + col));
        return {};
    };

    // 所有已登记迁移条目必须与已知迁移表严格一致（禁止异常/篡改版本名）
    for (const auto& [ver, name] : migs)
    {
        if (!is_known_kforge_migration_entry(ver, name))
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Unexpected schema_migrations entry: version=" + std::to_string(ver) +
                " name=" + name));
    }

    // v6 起已有持久化业务版本，禁止缺号登记被当作合法旧库升级或放行
    if (!migs.empty() && migs.rbegin()->first >= 6)
    {
        const int max_ver = migs.rbegin()->first;
        for (const auto& expected : kExpectedMigrations)
        {
            if (expected.version <= max_ver && !migs.contains(expected.version))
                return std::unexpected(util::Error::make<Kind::DbError>(
                    "Missing schema_migrations entry: " + std::to_string(expected.version)));
        }
    }

    if (migs.contains(1))
    {
        for (const char* t : {"libraries", "symbols", "footprints", "models_3d",
                              "symbol_footprint_links", "footprint_model_links"})
        {
            if (auto r = require_table(t); !r) return r;
        }
    }
    if (migs.contains(4))
    {
        if (auto r = require_table("component_libraries"); !r) return r;
    }
    if (migs.contains(5))
    {
        if (auto r = require_column("libraries", "source_key"); !r) return r;
        if (auto r = require_column("footprints", "source_key"); !r) return r;
        if (auto r = require_column("footprints", "footprint_lib_name"); !r) return r;
        if (auto r = verify_partial_unique_index(db, "libraries", "uq_libraries_source_key",
                                                 "source_key");
            !r)
            return r;
        if (auto r = verify_partial_unique_index(db, "footprints", "uq_footprints_source_key",
                                                 "source_key");
            !r)
            return r;
    }

    if (migs.contains(6))
    {
        for (const char* t : {"plugin_registry", "correspondence_issues", "import_sources",
                              "import_operations", "file_mutations", "imported_files",
                              "schema_migrations", "import_link_state", "kforge_data_revision"})
        {
            if (auto r = require_table(t); !r) return r;
        }
        if (auto r = require_column("symbols", "Kicad_Forge_ID"); !r) return r;
        if (auto r = require_column("symbols", "Pre_Kicad_Forge_ID"); !r) return r;
        if (auto r = require_column("libraries", "component_library_id"); !r) return r;
        if (auto r = require_column("component_libraries", "locked"); !r) return r;
        if (auto r = require_column("component_libraries", "protected"); !r) return r;

        // 核对 libraries.component_library_id 可空外键 + DEFAULT NULL（禁止 '' 默认值）
        auto lib_cols = read_table_columns(db, "libraries");
        if (!lib_cols) return std::unexpected(lib_cols.error());
        const auto* cl_col = find_column(*lib_cols, "component_library_id");
        if (!cl_col || cl_col->notnull ||
            (cl_col->has_default && to_lower_ascii(cl_col->dflt_value) != "null"))
        {
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Registered v6+ schema has invalid libraries.component_library_id default/nullability"));
        }
        auto lib_fks = read_foreign_keys(db, "libraries");
        if (!lib_fks) return std::unexpected(lib_fks.error());
        if (!has_foreign_key(*lib_fks, "component_library_id", "component_libraries", "id",
                             "SET DEFAULT"))
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Registered v6+ schema missing foreign key libraries.component_library_id -> component_libraries(id)"));

        auto sym_fks = read_foreign_keys(db, "symbols");
        if (!sym_fks) return std::unexpected(sym_fks.error());
        if (!has_foreign_key(*sym_fks, "library_id", "libraries", "id", "CASCADE"))
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Registered v6+ schema missing foreign key symbols.library_id -> libraries(id)"));

        auto sfl_fks = read_foreign_keys(db, "symbol_footprint_links");
        if (!sfl_fks) return std::unexpected(sfl_fks.error());
        if (!has_foreign_key(*sfl_fks, "symbol_id", "symbols", "id", "CASCADE") ||
            !has_foreign_key(*sfl_fks, "footprint_id", "footprints", "id", "CASCADE"))
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Registered v6+ schema missing foreign keys on symbol_footprint_links"));

        auto fml_fks = read_foreign_keys(db, "footprint_model_links");
        if (!fml_fks) return std::unexpected(fml_fks.error());
        if (!has_foreign_key(*fml_fks, "footprint_id", "footprints", "id", "CASCADE") ||
            !has_foreign_key(*fml_fks, "model_id", "models_3d", "id", "CASCADE"))
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Registered v6+ schema missing foreign keys on footprint_model_links"));

        if (auto rev = read_revision_row_strict(db); !rev)
            return std::unexpected(rev.error());
    }
    return {};
}

bool libraries_needs_fk_rebuild(sqlite3* db)
{
    auto cols = read_table_columns(db, "libraries");
    if (!cols) return true;
    const auto* cl = find_column(*cols, "component_library_id");
    if (!cl || cl->notnull)
        return true;
    if (cl->has_default && to_lower_ascii(cl->dflt_value) != "null")
        return true;
    auto fks = read_foreign_keys(db, "libraries");
    if (!fks) return true;
    return !has_foreign_key(*fks, "component_library_id", "component_libraries", "id", "SET DEFAULT");
}

/// 冲突/未解析行写报告文件留证（统一 UTF-8 路径）—— 迁移不猜目标，交用户显式重定位
void write_conflict_report(const fs::path& db_path, const SourceKeyBackfill& report)
{
    if (report.conflicts.empty() && report.libraries_unresolved == 0 &&
        report.footprints_unresolved == 0)
        return;
    fs::path report_path = db_path;
    report_path += ".source-key-report.txt";
    std::ofstream out(report_path, std::ios::binary);
    if (!out)
        return;
    out << "# KiCad_Forge 来源身份迁移报告\n";
    out << "# libraries: " << report.libraries_keyed << " keyed, "
        << report.libraries_unresolved << " unresolved\n";
    out << "# footprints: " << report.footprints_keyed << " keyed, "
        << report.footprints_unresolved << " unresolved\n";
    for (const auto& line : report.conflicts)
        out << line << "\n";
}

// Persistent invalidation follows the rows used by import reconciliation, including
// direct relationship edits and changes committed by another connection.
util::Result<void> install_link_tracking(sqlite3* db)
{
    std::string sql =
        "CREATE TABLE IF NOT EXISTS import_link_state("
        "id INTEGER PRIMARY KEY CHECK(id=1), dirty INTEGER NOT NULL CHECK(dirty IN (0,1)));"
        "INSERT OR IGNORE INTO import_link_state VALUES(1,1);";
    auto track = [&](const std::string& table, std::initializer_list<const char*> fields)
    {
        for (const std::string op : {"INSERT", "DELETE", "UPDATE"})
        {
            sql += "CREATE TRIGGER IF NOT EXISTS import_link_" + table + "_" + op
                 + " AFTER " + op + " ON " + table;
            if (op == "UPDATE")
            {
                std::string condition;
                for (const std::string field : fields)
                {
                    if (!condition.empty()) condition += " OR ";
                    condition += "OLD." + field + " IS NOT NEW." + field;
                }
                sql += " WHEN " + condition;
            }
            sql += " BEGIN UPDATE import_link_state SET dirty=1 WHERE id=1 AND dirty=0; END;";
        }
    };
    track("symbols", {"id", "footprint_ref"});
    track("footprints", {"id", "name", "footprint_lib_name", "source_key", "library_path"});
    track("symbol_footprint_links", {"symbol_id", "footprint_id", "link_type", "confidence"});
    return exec_checked(db, sql.c_str(), "Install import link tracking");
}

util::Result<void> apply_official_protection_and_default_library(
    sqlite3* db, const std::optional<std::string>& kicad_share_override)
{
    // 1. 标记官方 KiCad 组件库为 locked=1, protected=1（仅确有变化才写，避免无谓触发版本）
    if (auto r = exec_checked(
            db,
            "UPDATE component_libraries SET protected=1, locked=1 "
            "WHERE (COALESCE(protected,0) != 1 OR COALESCE(locked,0) != 1) AND ("
            "('/' || REPLACE(symbol_path, char(92), '/')) LIKE '%/share/kicad/%' OR "
            "('/' || REPLACE(symbol_path, char(92), '/')) LIKE '%/share/kicad' OR "
            "('/' || REPLACE(footprint_path, char(92), '/')) LIKE '%/share/kicad/%' OR "
            "('/' || REPLACE(footprint_path, char(92), '/')) LIKE '%/share/kicad' OR "
            "('/' || REPLACE(model_3d_path, char(92), '/')) LIKE '%/share/kicad/%' OR "
            "('/' || REPLACE(model_3d_path, char(92), '/')) LIKE '%/share/kicad')",
            "Protect official KiCad libraries");
        !r)
        return r;

    // 2. 插入或更新默认元件库（仅确有变化才改行）
    std::string share = kicad_share_override
                            ? *kicad_share_override
                            : kforge::platform::NativeKicadDetector::find_share_path();
    while (share.size() > 1 && (share.back() == '/' || share.back() == '\\'))
    {
        if (share.size() == 3 && share[1] == ':')
            break;
        share.pop_back();
    }

    std::string sym_path;
    std::string fp_path;
    std::string m3d_path;
    if (!share.empty())
    {
        const fs::path share_dir = path_from_utf8(share);
        const std::string base = kforge::platform::detail::path_to_utf8_generic(share_dir);
        auto check_subdir = [&](const char* sub) -> std::string
        {
            std::error_code ec;
            if (fs::is_directory(share_dir / sub, ec) && !ec)
                return (base.back() == '/' ? base : base + "/") + sub;
            return "";
        };
        sym_path = check_subdir("symbols");
        fp_path = check_subdir("footprints");
        m3d_path = check_subdir("3dmodels");
    }

    const bool has_valid_kicad = !sym_path.empty() || !fp_path.empty() || !m3d_path.empty();
    if (has_valid_kicad)
    {
        kforge::util::log_info{}("KiCad detected at {}", share);
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "INSERT INTO component_libraries(id,name,symbol_path,footprint_path,"
            "model_3d_path,locked,protected) "
            "VALUES('default','KiCad Libraries',?1,?2,?3,1,1) "
            "ON CONFLICT(id) DO UPDATE SET "
            "symbol_path=excluded.symbol_path, footprint_path=excluded.footprint_path, "
            "model_3d_path=excluded.model_3d_path, locked=1, protected=1 "
            "WHERE symbol_path IS NOT excluded.symbol_path "
            "OR footprint_path IS NOT excluded.footprint_path "
            "OR model_3d_path IS NOT excluded.model_3d_path "
            "OR COALESCE(locked,0) != 1 OR COALESCE(protected,0) != 1";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return std::unexpected(make_sqlite_error(db, "Default library upsert prepare"));
        const int b1 = sqlite3_bind_text(stmt, 1, sym_path.c_str(),
                                         static_cast<int>(sym_path.size()), SQLITE_TRANSIENT);
        const int b2 = sqlite3_bind_text(stmt, 2, fp_path.c_str(),
                                         static_cast<int>(fp_path.size()), SQLITE_TRANSIENT);
        const int b3 = sqlite3_bind_text(stmt, 3, m3d_path.c_str(),
                                         static_cast<int>(m3d_path.size()), SQLITE_TRANSIENT);
        if (b1 != SQLITE_OK || b2 != SQLITE_OK || b3 != SQLITE_OK)
        {
            auto err = make_sqlite_error(db, "Default library upsert bind");
            sqlite3_finalize(stmt);
            return std::unexpected(std::move(err));
        }
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_sqlite_error(db, "Default library upsert step"));
        kforge::util::log_info{}("DB: default component library -> {}", share);
    }
    else
    {
        if (!share.empty())
            kforge::util::log_warn{}(
                "KiCad share path {} has no library subdirectories — skipping auto-import", share);
        else
            kforge::util::log_info{}("KiCad not found — skipping auto-import");

        if (auto r = exec_checked(
                db,
                "UPDATE component_libraries SET locked=0, protected=0 "
                "WHERE id='default' "
                "AND COALESCE(symbol_path,'')='' "
                "AND COALESCE(footprint_path,'')='' "
                "AND COALESCE(model_3d_path,'')='' "
                "AND (COALESCE(locked,0) != 0 OR COALESCE(protected,0) != 0)",
                "Unlock empty default library");
            !r)
            return r;
        if (auto r = exec_checked(
                db,
                "INSERT OR IGNORE INTO component_libraries(id,name,locked,protected) "
                "SELECT 'default','KiCad Libraries',0,0 "
                "WHERE NOT EXISTS (SELECT 1 FROM component_libraries)",
                "Seed editable default library");
            !r)
            return r;
    }
    return {};
}

fs::path choose_unique_backup_path(const fs::path& db_path)
{
    fs::path candidate = db_path;
    candidate += ".pre-upgrade-v7.bak";
    std::error_code ec;
    if (!fs::exists(candidate, ec) && !ec)
        return candidate;

    const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    for (int n = 1; n < 10000; ++n)
    {
        fs::path alt = db_path;
        alt += ".pre-upgrade-v7." + std::to_string(stamp) + "." + std::to_string(n) + ".bak";
        ec.clear();
        if (!fs::exists(alt, ec) && !ec)
            return alt;
    }
    fs::path fallback = db_path;
    fallback += ".pre-upgrade-v7." + std::to_string(stamp) + ".bak";
    return fallback;
}

std::size_t skip_sql_ws_and_comments(std::string_view sql, std::size_t i = 0)
{
    while (i < sql.size())
    {
        while (i < sql.size() && std::isspace(static_cast<unsigned char>(sql[i])))
            ++i;
        if (i + 1 < sql.size() && sql[i] == '-' && sql[i + 1] == '-')
        {
            while (i < sql.size() && sql[i] != '\n')
                ++i;
            continue;
        }
        if (i + 1 < sql.size() && sql[i] == '/' && sql[i + 1] == '*')
        {
            i += 2;
            while (i + 1 < sql.size() && !(sql[i] == '*' && sql[i + 1] == '/'))
                ++i;
            if (i + 1 < sql.size())
                i += 2;
            continue;
        }
        break;
    }
    return i;
}

bool is_whitespace_or_sql_comments_only(std::string_view tail)
{
    return skip_sql_ws_and_comments(tail, 0) == tail.size();
}

/// 识别不能包在 BEGIN...COMMIT 里的维护/事务控制 SQL（跳过前导空白与注释）。
bool is_maintenance_or_control_sql(std::string_view sql)
{
    std::size_t i = skip_sql_ws_and_comments(sql, 0);
    std::size_t start = i;
    while (i < sql.size() && std::isalpha(static_cast<unsigned char>(sql[i])))
        ++i;
    std::string kw = to_lower_ascii(std::string(sql.substr(start, i - start)));
    return kw == "pragma" || kw == "vacuum" || kw == "analyze" || kw == "reindex" ||
           kw == "begin" || kw == "commit" || kw == "end" || kw == "rollback" ||
           kw == "savepoint" || kw == "release" || kw == "attach" || kw == "detach";
}

constexpr const char* kFinalSchemaStatements[] = {
    R"SQL(CREATE TABLE IF NOT EXISTS component_libraries (
        id TEXT PRIMARY KEY, name TEXT NOT NULL,
        symbol_path TEXT DEFAULT '', footprint_path TEXT DEFAULT '',
        model_3d_path TEXT DEFAULT '', enabled INTEGER DEFAULT 1,
        sort_order INTEGER DEFAULT 0, created_at TEXT DEFAULT (datetime('now')),
        locked INTEGER DEFAULT 0, protected INTEGER DEFAULT 0
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS libraries (
        id TEXT PRIMARY KEY, name TEXT NOT NULL, file_path TEXT NOT NULL,
        component_library_id TEXT DEFAULT NULL REFERENCES component_libraries(id) ON DELETE SET DEFAULT,
        description TEXT DEFAULT '', created_at TEXT DEFAULT (datetime('now')),
        updated_at TEXT DEFAULT (datetime('now')),
        source_key TEXT
    ))SQL",
    R"SQL(CREATE UNIQUE INDEX IF NOT EXISTS uq_libraries_source_key
          ON libraries(source_key) WHERE source_key IS NOT NULL)SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS symbols (
        id TEXT PRIMARY KEY, library_id TEXT NOT NULL REFERENCES libraries(id) ON DELETE CASCADE,
        name TEXT NOT NULL, lib_id TEXT NOT NULL, default_value TEXT DEFAULT '',
        footprint_ref TEXT DEFAULT '', datasheet TEXT DEFAULT '',
        description TEXT DEFAULT '', mpn TEXT DEFAULT '',
        reference_prefix TEXT DEFAULT 'U', is_power INTEGER DEFAULT 0,
        pin_count INTEGER DEFAULT 0, component_type TEXT DEFAULT 'Unknown',
        package_type TEXT DEFAULT 'Unknown', properties_json TEXT DEFAULT '{}',
        Kicad_Forge_ID TEXT DEFAULT '', Pre_Kicad_Forge_ID TEXT DEFAULT '',
        created_at TEXT DEFAULT (datetime('now')),
        UNIQUE(library_id, name)
    ))SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS idx_symbols_name_id ON symbols(name,id))SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS idx_symbols_component_type ON symbols(component_type))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS footprints (
        id TEXT PRIMARY KEY, name TEXT NOT NULL, library_path TEXT DEFAULT '',
        description TEXT DEFAULT '', tags TEXT DEFAULT '',
        pad_count INTEGER DEFAULT 0, courtyard_w REAL DEFAULT 0,
        courtyard_h REAL DEFAULT 0, package_type TEXT DEFAULT 'Unknown',
        properties_json TEXT DEFAULT '{}', created_at TEXT DEFAULT (datetime('now')),
        source_key TEXT, footprint_lib_name TEXT DEFAULT ''
    ))SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS idx_footprints_name ON footprints(name))SQL",
    R"SQL(CREATE UNIQUE INDEX IF NOT EXISTS uq_footprints_source_key
          ON footprints(source_key) WHERE source_key IS NOT NULL)SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS ix_footprints_ref
          ON footprints(footprint_lib_name, name))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS models_3d (
        id TEXT PRIMARY KEY, file_path TEXT NOT NULL UNIQUE,
        format TEXT DEFAULT 'step', description TEXT DEFAULT '',
        width REAL DEFAULT 0, height REAL DEFAULT 0, depth REAL DEFAULT 0,
        source TEXT DEFAULT 'unknown', created_at TEXT DEFAULT (datetime('now'))
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS symbol_footprint_links (
        id TEXT PRIMARY KEY,
        symbol_id TEXT NOT NULL REFERENCES symbols(id) ON DELETE CASCADE,
        footprint_id TEXT NOT NULL REFERENCES footprints(id) ON DELETE CASCADE,
        link_type TEXT DEFAULT 'explicit', confidence REAL DEFAULT 1.0,
        created_at TEXT DEFAULT (datetime('now')),
        UNIQUE(symbol_id, footprint_id)
    ))SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS idx_sfl_footprint ON symbol_footprint_links(footprint_id))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS footprint_model_links (
        id TEXT PRIMARY KEY,
        footprint_id TEXT NOT NULL REFERENCES footprints(id) ON DELETE CASCADE,
        model_id TEXT NOT NULL REFERENCES models_3d(id) ON DELETE CASCADE,
        link_type TEXT DEFAULT 'explicit',
        created_at TEXT DEFAULT (datetime('now')),
        UNIQUE(footprint_id, model_id)
    ))SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS idx_fml_model ON footprint_model_links(model_id))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS plugin_registry (
        id TEXT PRIMARY KEY, name TEXT NOT NULL, version TEXT NOT NULL,
        author TEXT DEFAULT '', description TEXT DEFAULT '',
        manifest_path TEXT NOT NULL, binary_path TEXT NOT NULL,
        enabled INTEGER DEFAULT 1, installed_at TEXT DEFAULT (datetime('now'))
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS correspondence_issues (
        id TEXT PRIMARY KEY, component_id TEXT NOT NULL,
        issue_type TEXT NOT NULL, severity TEXT DEFAULT 'Warning',
        message TEXT DEFAULT '', resolved INTEGER DEFAULT 0,
        resolved_at TEXT, created_at TEXT DEFAULT (datetime('now'))
    ))SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS idx_ci_component ON correspondence_issues(component_id))SQL",
    R"SQL(CREATE INDEX IF NOT EXISTS idx_ci_resolved ON correspondence_issues(resolved))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS import_sources (
        id TEXT PRIMARY KEY, target_library_id TEXT NOT NULL,
        provider TEXT NOT NULL, external_id TEXT NOT NULL,
        symbol_id TEXT NOT NULL, symbol_name TEXT NOT NULL,
        content_digest TEXT NOT NULL,
        updated_at TEXT DEFAULT (datetime('now')),
        UNIQUE(target_library_id, provider, external_id)
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS import_operations (
        id TEXT PRIMARY KEY, request_digest TEXT NOT NULL, result_json TEXT NOT NULL,
        created_at TEXT DEFAULT (datetime('now'))
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS file_mutations (
        id TEXT PRIMARY KEY, state TEXT NOT NULL, plan_json TEXT NOT NULL,
        created_at TEXT DEFAULT (datetime('now'))
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS imported_files (
        file_path TEXT PRIMARY KEY,
        mtime INTEGER NOT NULL,
        imported_at TEXT DEFAULT (datetime('now'))
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS schema_migrations (
        version INTEGER PRIMARY KEY, name TEXT NOT NULL,
        applied_at TEXT DEFAULT (datetime('now'))
    ))SQL",

    R"SQL(CREATE TABLE IF NOT EXISTS kforge_data_revision (
        id INTEGER PRIMARY KEY CHECK(id = 1),
        revision INTEGER NOT NULL CHECK(typeof(revision) = 'integer' AND revision >= 0)
    ))SQL",
};

util::Result<void> register_and_verify_schema(sqlite3* db)
{
    auto existing = read_schema_migrations(db);
    if (!existing)
        return std::unexpected(existing.error());

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO schema_migrations(version,name) VALUES(?1,?2)", -1,
                           &stmt, nullptr) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db, "Register schema_migrations prepare"));
    for (const auto& entry : kExpectedMigrations)
    {
        if (auto it = existing->find(entry.version); it != existing->end())
        {
            if (it->second != entry.name)
            {
                sqlite3_finalize(stmt);
                return std::unexpected(util::Error::make<Kind::DbError>(
                    "Conflicting schema_migrations entry for version " +
                    std::to_string(entry.version) + ": expected " + entry.name + ", found " +
                    it->second));
            }
            continue;
        }
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        if (sqlite3_bind_int(stmt, 1, entry.version) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 2, entry.name, -1, SQLITE_STATIC) != SQLITE_OK)
        {
            auto err = make_sqlite_error(db, "Register schema_migrations bind");
            sqlite3_finalize(stmt);
            return std::unexpected(std::move(err));
        }
        if (sqlite3_step(stmt) != SQLITE_DONE)
        {
            auto err = make_sqlite_error(db, "Register schema_migrations step");
            sqlite3_finalize(stmt);
            return std::unexpected(std::move(err));
        }
        if (sqlite3_changes(db) != 1)
        {
            sqlite3_finalize(stmt);
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Register schema_migrations failed to insert version " +
                std::to_string(entry.version) + " (changes=" + std::to_string(sqlite3_changes(db)) +
                ")"));
        }
    }
    sqlite3_finalize(stmt);

    // 最终校验同时覆盖登记完整性、结构与外键，防止触发器静默漏登
    auto final_migs = read_schema_migrations(db);
    if (!final_migs)
        return std::unexpected(final_migs.error());
    if (!final_migs->contains(Database::kLatestSchemaVersion))
        return std::unexpected(util::Error::make<Kind::DbError>(
            "schema_migrations verification failed for the current version"));
    if (auto valid = validate_registered_schema(db, *final_migs); !valid)
        return valid;
    return check_foreign_keys_clean(db);
}

}  // namespace

namespace detail
{
namespace
{
thread_local ActiveTagNode* g_active_writers_head = nullptr;
thread_local ActiveTagNode* g_active_readers_head = nullptr;

bool list_contains_tag(const ActiveTagNode* head, const void* tag) noexcept
{
    if (!tag)
        return false;
    for (const ActiveTagNode* cur = head; cur != nullptr; cur = cur->prev)
        if (cur->tag == tag)
            return true;
    return false;
}

void link_node(ActiveTagNode*& head, ActiveTagNode& node) noexcept
{
    if (!node.tag)
        return;
    node.prev = head;
    head = &node;
}

void unlink_node(ActiveTagNode*& head, ActiveTagNode& node) noexcept
{
    if (!node.tag)
        return;
    ActiveTagNode** cur = &head;
    while (*cur)
    {
        if (*cur == &node)
        {
            *cur = node.prev;
            node.prev = nullptr;
            node.tag = nullptr;
            return;
        }
        cur = &((*cur)->prev);
    }
    node.prev = nullptr;
    node.tag = nullptr;
}

void relink_node(ActiveTagNode*& head, ActiveTagNode& old_node, ActiveTagNode& new_node) noexcept
{
    if (!old_node.tag)
        return;
    ActiveTagNode** cur = &head;
    while (*cur)
    {
        if (*cur == &old_node)
        {
            new_node.tag = old_node.tag;
            new_node.prev = old_node.prev;
            *cur = &new_node;
            old_node.tag = nullptr;
            old_node.prev = nullptr;
            return;
        }
        cur = &((*cur)->prev);
    }
    new_node.tag = nullptr;
    new_node.prev = nullptr;
}
}  // namespace

bool thread_has_active_writer(const void* tag) noexcept
{
    return list_contains_tag(g_active_writers_head, tag);
}

bool thread_has_active_reader(const void* tag) noexcept
{
    return list_contains_tag(g_active_readers_head, tag);
}

void link_active_writer(ActiveTagNode& node) noexcept
{
    link_node(g_active_writers_head, node);
}

void unlink_active_writer(ActiveTagNode& node) noexcept
{
    unlink_node(g_active_writers_head, node);
}

void relink_active_writer(ActiveTagNode& old_node, ActiveTagNode& new_node) noexcept
{
    relink_node(g_active_writers_head, old_node, new_node);
}

void link_active_reader(ActiveTagNode& node) noexcept
{
    link_node(g_active_readers_head, node);
}

void unlink_active_reader(ActiveTagNode& node) noexcept
{
    unlink_node(g_active_readers_head, node);
}
}  // namespace detail

Database::~Database()
{
    // 先标记关闭并释放独立 reader，最后释放 writer 的长期语句与连接；
    // 绝不持有 writer 锁等待 reader 退出。
    close_reader();
    std::lock_guard lock(mutex_);  // 等仍在跑的 session 结束再关连接
    if (db_)
    {
        data_revision_.close();
        sqlite3* doomed = std::exchange(db_, nullptr);
        const int rc = sqlite3_close(doomed);
        if (rc == SQLITE_BUSY)
        {
            kforge::util::log_error{}(
                "DB: writer sqlite3_close returned SQLITE_BUSY during destruction; falling back to sqlite3_close_v2");
            sqlite3_close_v2(doomed);
        }
    }
}

void Database::close_reader() noexcept
{
    closing_.store(true, std::memory_order_release);
    std::lock_guard lock(reader_mutex_);
    if (!reader_db_)
        return;
    sqlite3* doomed = std::exchange(reader_db_, nullptr);
    const int rc = sqlite3_close(doomed);
    if (rc == SQLITE_BUSY)
    {
        reader_leak_count_.fetch_add(1, std::memory_order_acq_rel);
        kforge::util::log_error{}(
            "DB: reader sqlite3_close returned SQLITE_BUSY during shutdown; recording leak and using sqlite3_close_v2");
        sqlite3_close_v2(doomed);
    }
    else if (rc != SQLITE_OK)
    {
        kforge::util::log_error{}("DB: reader sqlite3_close failed (rc={}); using sqlite3_close_v2", rc);
        sqlite3_close_v2(doomed);
    }
}

void Database::retire_reader_locked(const char* reason, bool leaked_stmts) noexcept
{
    if (!reader_db_)
        return;
    const char* safe_reason = reason ? reason : "unknown cleanup failure";
    sqlite3* doomed = std::exchange(reader_db_, nullptr);
    const int rc = sqlite3_close(doomed);
    if (rc == SQLITE_BUSY)
    {
        // 先以不分配内存的原子/POD 状态记录泄漏并按阈值停用 reader，再在 try/catch 内记录日志
        const auto leaks = reader_leak_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (leaks >= kMaxReaderLeaks)
        {
            reader_disabled_ = true;
            reader_disabled_flag_.store(true, std::memory_order_release);
            try
            {
                reader_disable_reason_ =
                    std::string("Reader disabled after repeated resource leaks (") + safe_reason + ")";
            }
            catch (...)
            {
            }
        }
        else
        {
            // 仅在退化为 sqlite3_close_v2 的异常路径绑定生命周期探针：
            // SQLite 在原所有者释放全部遗留语句/游标真正销毁连接时调用 xDestroy，
            // 未释放前拒绝按需重开新 reader。
            try
            {
                auto lifetime = std::make_shared<int>(0);
                retiring_reader_ = lifetime;
                const int frc = sqlite3_create_function_v2(
                    doomed, "kforge_retired_reader", 0, SQLITE_UTF8 | SQLITE_DIRECTONLY,
                    new std::shared_ptr<int>(std::move(lifetime)),
                    [](sqlite3_context* ctx, int, sqlite3_value**) { sqlite3_result_null(ctx); },
                    nullptr, nullptr,
                    [](void* p) { delete static_cast<std::shared_ptr<int>*>(p); });
                if (frc != SQLITE_OK)
                {
                    reader_disabled_ = true;
                    reader_disabled_flag_.store(true, std::memory_order_release);
                    reader_disable_reason_ =
                        "Reader disabled: failed to attach retirement lifetime probe";
                }
            }
            catch (...)
            {
                reader_disabled_ = true;
                reader_disabled_flag_.store(true, std::memory_order_release);
            }
        }
        try
        {
            kforge::util::log_error{}(
                "DB: reader cleanup failed ({}); sqlite3_close returned SQLITE_BUSY "
                "(leaked_stmts={}, total_leaks={}); using sqlite3_close_v2 fallback",
                safe_reason, leaked_stmts, leaks);
        }
        catch (...)
        {
        }
        sqlite3_close_v2(doomed);
    }
    else if (rc != SQLITE_OK)
    {
        try
        {
            kforge::util::log_error{}(
                "DB: reader cleanup failed ({}); sqlite3_close returned rc={}; using sqlite3_close_v2",
                safe_reason, rc);
        }
        catch (...)
        {
        }
        sqlite3_close_v2(doomed);
    }
    else
    {
        try
        {
            kforge::util::log_warn{}(
                "DB: retired and closed reader connection cleanly after cleanup failure: {}",
                safe_reason);
        }
        catch (...)
        {
        }
    }
}

util::Result<void> Database::open_reader_locked(std::chrono::steady_clock::time_point deadline)
{
    if (reader_disabled_)
    {
        return std::unexpected(util::Error::make<Kind::DbError>(
            reader_disable_reason_.empty() ? std::string("Database reader connection is disabled")
                                           : reader_disable_reason_));
    }
    if (!retiring_reader_.expired())
    {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Previous read connection still has outstanding resources"));
    }
    if (reader_db_)
        return {};

    const std::string utf8 = path_to_utf8(path_);
    if (utf8.empty() || is_memory())
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Cannot open independent reader for non-file database"));

    // 检查 WAL 辅助文件（-wal / -shm）若存在时的基本可访问性，避免半初始化残留
    {
        fs::path wal_path = path_;
        wal_path += "-wal";
        fs::path shm_path = path_;
        shm_path += "-shm";
        for (const fs::path& aux : {wal_path, shm_path})
        {
            std::error_code ec;
            const auto st = fs::symlink_status(aux, ec);
            if (st.type() == fs::file_type::not_found)
                continue;
            if (ec)
                return std::unexpected(util::Error::make<Kind::DbError>(
                    "Cannot inspect WAL auxiliary file: " + path_to_utf8(aux)));
            if (st.type() == fs::file_type::directory)
                return std::unexpected(util::Error::make<Kind::DbError>(
                    "WAL auxiliary path is a directory: " + path_to_utf8(aux)));
        }
    }

    sqlite3* conn = nullptr;
    auto close_half_init = [&]() noexcept
    {
        if (conn)
        {
            const int crc = sqlite3_close(conn);
            if (crc == SQLITE_BUSY)
                sqlite3_close_v2(conn);
            conn = nullptr;
        }
    };

    // 显式禁用共享缓存（SQLITE_OPEN_PRIVATECACHE），不使用 immutable URI
    const int rc = sqlite3_open_v2(utf8.c_str(), &conn,
                                   SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, nullptr);
    if (rc != SQLITE_OK || sqlite3_db_readonly(conn, "main") != 1)
    {
        auto err = rc != SQLITE_OK
                       ? make_sqlite_error(conn, "Open independent reader", rc)
                       : util::Error::make<Kind::DbError>(
                             "Independent reader connection is not read-only");
        close_half_init();
        return std::unexpected(std::move(err));
    }

    constexpr int kDefaultReaderBusyTimeoutMs = 5000;
    int busy_ms = kDefaultReaderBusyTimeoutMs;
    if (deadline != std::chrono::steady_clock::time_point::max())
    {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - std::chrono::steady_clock::now())
                             .count();
        busy_ms = static_cast<int>(std::clamp<std::int64_t>(rem, 1, kDefaultReaderBusyTimeoutMs));
    }
    if (sqlite3_busy_timeout(conn, busy_ms) != SQLITE_OK)
    {
        auto err = make_sqlite_error(conn, "Reader busy_timeout");
        close_half_init();
        return std::unexpected(std::move(err));
    }

    if (auto qo = exec_checked(conn, "PRAGMA query_only=ON", "Reader query_only=ON"); !qo)
    {
        close_half_init();
        return std::unexpected(qo.error());
    }
    auto qo_verify = query_pragma_int(conn, "PRAGMA query_only", "Verify reader query_only");
    if (!qo_verify || *qo_verify != 1)
    {
        auto err = qo_verify
                       ? util::Error::make<Kind::DbError>("Reader PRAGMA query_only verification failed")
                       : qo_verify.error();
        close_half_init();
        return std::unexpected(std::move(err));
    }

    // 探测 WAL 辅助文件权限与可读性：若 -shm/-wal 权限不足会在此失败并释放半初始化连接
    auto jm = query_pragma_text(conn, "PRAGMA main.journal_mode", "Verify reader WAL journal_mode");
    if (!jm)
    {
        close_half_init();
        return std::unexpected(jm.error());
    }
    if (to_lower_ascii(*jm) != "wal")
    {
        close_half_init();
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Independent reader requires WAL journal_mode, got: " + *jm));
    }

    // 探测完成后统一将 WAL reader 基准 busy_timeout 恢复为默认 5000ms，绝不遗留首次短预算值
    if (busy_ms != kDefaultReaderBusyTimeoutMs &&
        sqlite3_busy_timeout(conn, kDefaultReaderBusyTimeoutMs) != SQLITE_OK)
    {
        auto err = make_sqlite_error(conn, "Restore reader default busy_timeout");
        close_half_init();
        return std::unexpected(std::move(err));
    }

    reader_db_ = conn;
    reader_open_count_.fetch_add(1, std::memory_order_acq_rel);
    return {};
}

Database::ReadSnapOutcome Database::run_read_snapshot_impl(
    std::optional<std::chrono::milliseconds> budget,
    const std::function<util::Result<void>(const ReadSnapshot&)>& fn)
{
    auto is_busy_err = [](const util::Error& e) noexcept
    {
        const int ext = e.sqlite_extended_code();
        const int primary = ext & 0xff;
        return primary == SQLITE_BUSY || primary == SQLITE_LOCKED ||
               e.message().find("SQLITE_BUSY") != std::string::npos;
    };

    if (closing_.load(std::memory_order_acquire))
    {
        return {ReadSnapStatus::Error,
                util::Error::make<Kind::DbError>("Database is closing; read snapshot rejected")};
    }

    if (detail::thread_has_active_reader(this))
    {
        return {ReadSnapStatus::Error,
                util::Error::make<Kind::DbError>(
                    "Re-entrant with_read_snapshot call on the same Database is forbidden")};
    }
    if (detail::thread_has_active_writer(this))
    {
        return {ReadSnapStatus::Error,
                util::Error::make<Kind::DbError>(
                    "Nesting read snapshot inside an active writer session on the same Database is forbidden")};
    }

    const bool has_budget = budget.has_value();
    const auto deadline =
        has_budget ? (std::chrono::steady_clock::now() +
                      std::max(*budget, std::chrono::milliseconds(0)))
                   : std::chrono::steady_clock::time_point::max();

    const bool use_reader = !is_memory() && is_wal_;
    std::unique_lock<std::timed_mutex> lock(use_reader ? reader_mutex_ : mutex_, std::defer_lock);
    if (has_budget)
    {
        if (!lock.try_lock_until(deadline))
            return {ReadSnapStatus::Busy, std::nullopt};
    }
    else
    {
        lock.lock();
    }

    if (closing_.load(std::memory_order_acquire))
    {
        return {ReadSnapStatus::Error,
                util::Error::make<Kind::DbError>("Database is closing; queued read aborted")};
    }

    sqlite3* conn = nullptr;
    if (use_reader)
    {
        if (!reader_db_)
        {
            auto opened = open_reader_locked(deadline);
            if (!opened)
            {
                if (has_budget && is_busy_err(opened.error()) &&
                    std::chrono::steady_clock::now() >= deadline)
                    return {ReadSnapStatus::Busy, std::nullopt};
                return {ReadSnapStatus::Error, std::move(opened.error())};
            }
        }
        conn = reader_db_;
    }
    else
    {
        conn = db_;
        if (!conn)
            return {ReadSnapStatus::Error,
                    util::Error::make<Kind::DbError>("Main database connection is not open")};
        // 不误回滚上层事务
        if (sqlite3_get_autocommit(conn) == 0)
        {
            return {ReadSnapStatus::Error,
                    util::Error::make<Kind::DbError>(
                        "Cannot start read snapshot while an outer transaction is active")};
        }
    }

    // 首次修改临时配置或开始读事务前建立不抛异常的作用域清理：
    // 先以不分配内存的栈 POD 状态完成检测、撤下 reader 或触发主连接停写，
    // 诊断字符串组装全部放在 try/catch(...) 兜底内，绝不因内存分配触发 std::terminate。
    struct ReadCleanupGuard
    {
        Database* self;
        sqlite3* conn;
        bool is_reader;
        bool own_tx{false};
        bool busy_modified{false};
        int saved_busy_timeout{5000};
        bool query_only_modified{false};
        int saved_query_only{0};
        bool finished{false};
        std::optional<util::Error> cleanup_error;

        void finish() noexcept
        {
            if (finished || !conn)
                return;
            finished = true;

            bool failed = false;
            // 1. 统计遗留语句（不替外部所有者 finalize，仅识别 DataRevision 已 reset 的长期语句）
            int stray_stmts = 0;
            int busy_stmts = 0;
            for (sqlite3_stmt* s = sqlite3_next_stmt(conn, nullptr); s != nullptr;
                 s = sqlite3_next_stmt(conn, s))
            {
                const bool busy = (sqlite3_stmt_busy(s) != 0);
                if (!is_reader && self->data_revision_.owns_statement(s) && !busy)
                    continue;
                ++stray_stmts;
                if (busy)
                    ++busy_stmts;
            }
            if (stray_stmts > 0)
                failed = true;

            // 2. 仅结束本作用域开启的自有读事务（绝不误回滚上层事务）
            int rollback_rc = SQLITE_OK;
            if (own_tx && sqlite3_get_autocommit(conn) == 0)
            {
                rollback_rc = sqlite3_exec(conn, "ROLLBACK", nullptr, nullptr, nullptr);
                if (rollback_rc != SQLITE_OK)
                    failed = true;
            }

            // 3. 复原临时配置（query_only 与原始 busy_timeout）并核验生效
            int qo_rc = SQLITE_OK;
            bool qo_mismatch = false;
            if (query_only_modified)
            {
                const char* restore_sql =
                    saved_query_only ? "PRAGMA query_only=ON" : "PRAGMA query_only=OFF";
                qo_rc = sqlite3_exec(conn, restore_sql, nullptr, nullptr, nullptr);
                if (qo_rc != SQLITE_OK)
                {
                    failed = true;
                }
                else
                {
                    sqlite3_stmt* verify_stmt = nullptr;
                    bool verified_ok = false;
                    if (sqlite3_prepare_v2(conn, "PRAGMA query_only", -1, &verify_stmt, nullptr) ==
                        SQLITE_OK)
                    {
                        if (sqlite3_step(verify_stmt) == SQLITE_ROW &&
                            sqlite3_column_int(verify_stmt, 0) == saved_query_only)
                            verified_ok = true;
                        sqlite3_finalize(verify_stmt);
                    }
                    if (!verified_ok)
                    {
                        qo_mismatch = true;
                        failed = true;
                    }
                }
            }

            int busy_rc = SQLITE_OK;
            bool busy_mismatch = false;
            if (busy_modified)
            {
                busy_rc = sqlite3_busy_timeout(conn, saved_busy_timeout);
                if (busy_rc != SQLITE_OK)
                {
                    failed = true;
                }
                else
                {
                    sqlite3_stmt* verify_stmt = nullptr;
                    bool verified_ok = false;
                    if (sqlite3_prepare_v2(conn, "PRAGMA busy_timeout", -1, &verify_stmt,
                                           nullptr) == SQLITE_OK)
                    {
                        if (sqlite3_step(verify_stmt) == SQLITE_ROW &&
                            sqlite3_column_int(verify_stmt, 0) == saved_busy_timeout)
                            verified_ok = true;
                        sqlite3_finalize(verify_stmt);
                    }
                    if (!verified_ok)
                    {
                        busy_mismatch = true;
                        failed = true;
                    }
                }
            }

            // 4. 核对 autocommit 与 txn_state
            const bool autocommit_zero = (sqlite3_get_autocommit(conn) == 0);
            if (autocommit_zero)
                failed = true;
            const int txn = sqlite3_txn_state(conn, "main");
            if (txn != SQLITE_TXN_NONE)
                failed = true;

            if (!failed)
                return;

            // 先执行不依赖堆分配的安全动作（停写原子标志或撤下 reader）
            if (!is_reader)
                self->writer_state_.halt_noalloc();

            std::string problems;
            try
            {
                auto append_problem = [&](const std::string& p) {
                    if (!problems.empty())
                        problems += "; ";
                    problems += p;
                };
                if (stray_stmts > 0)
                    append_problem("leaked prepared statements remaining (total=" +
                                   std::to_string(stray_stmts) + ", busy=" +
                                   std::to_string(busy_stmts) + ")");
                if (rollback_rc != SQLITE_OK)
                    append_problem("ROLLBACK failed (rc=" + std::to_string(rollback_rc) + ")");
                if (qo_rc != SQLITE_OK)
                    append_problem("restore PRAGMA query_only failed (rc=" +
                                   std::to_string(qo_rc) + ")");
                if (qo_mismatch)
                    append_problem("restored PRAGMA query_only value mismatch");
                if (busy_rc != SQLITE_OK)
                    append_problem("restore sqlite3_busy_timeout failed (rc=" +
                                   std::to_string(busy_rc) + ")");
                if (busy_mismatch)
                    append_problem("restored PRAGMA busy_timeout value mismatch");
                if (autocommit_zero)
                    append_problem("connection remained in active transaction (autocommit=0)");
                if (txn != SQLITE_TXN_NONE)
                    append_problem("main txn_state remained non-idle (" + std::to_string(txn) + ")");
                cleanup_error = util::Error::make<Kind::DbError>(
                    "Read snapshot cleanup failed: " + problems);
            }
            catch (...)
            {
                // 诊断字符串分配失败时仍保持已生效的安全状态，绝不 terminate
            }

            if (is_reader)
            {
                self->retire_reader_locked(
                    problems.empty() ? "read snapshot cleanup failed" : problems.c_str(),
                    stray_stmts > 0);
            }
            else
            {
                try
                {
                    self->writer_state_.halt(
                        problems.empty()
                            ? std::string("Main connection read snapshot cleanup failed")
                            : ("Main connection read snapshot cleanup failed: " + problems));
                }
                catch (...)
                {
                    self->writer_state_.halt_noalloc();
                }
            }
        }

        ~ReadCleanupGuard() noexcept { finish(); }
    } cleanup{this, conn, use_reader};

    // WAL 独立 reader 始终以 5000ms 作为基准默认超时，限时读取结束后统一恢复为 5000ms；
    // 串行主连接读则保存并精确复原连接原有的 busy_timeout（兼容非默认配置）。
    if (use_reader)
    {
        cleanup.saved_busy_timeout = 5000;
    }
    else
    {
        auto prev_busy = query_pragma_int(conn, "PRAGMA busy_timeout", "Read prior busy_timeout");
        if (!prev_busy)
            return {ReadSnapStatus::Error, std::move(prev_busy.error())};
        cleanup.saved_busy_timeout = *prev_busy;
    }

    auto apply_remaining_busy = [&](bool allow_zero_initial) -> util::Result<void>
    {
        int ms = cleanup.saved_busy_timeout;
        if (has_budget)
        {
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 deadline - std::chrono::steady_clock::now())
                                 .count();
            if (rem <= 0 && !allow_zero_initial)
                return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                    "SQLITE_BUSY read snapshot budget exhausted", SQLITE_BUSY));
            ms = static_cast<int>(std::clamp<std::int64_t>(rem, 0, 5000));
        }
        if (sqlite3_busy_timeout(conn, ms) != SQLITE_OK)
            return std::unexpected(make_sqlite_error(conn, "Set read busy_timeout"));
        cleanup.busy_modified = true;
        return {};
    };

    if (auto b = apply_remaining_busy(/*allow_zero_initial=*/true); !b)
    {
        if (has_budget && is_busy_err(b.error()))
            return {ReadSnapStatus::Busy, std::nullopt};
        return {ReadSnapStatus::Error, std::move(b.error())};
    }

    if (!use_reader)
    {
        auto prev_qo = query_pragma_int(conn, "PRAGMA query_only", "Read main query_only");
        if (!prev_qo)
            return {ReadSnapStatus::Error, std::move(prev_qo.error())};
        cleanup.saved_query_only = *prev_qo;
        if (auto set_qo = exec_checked(conn, "PRAGMA query_only=ON", "Enable main query_only");
            !set_qo)
            return {ReadSnapStatus::Error, std::move(set_qo.error())};
        cleanup.query_only_modified = true;
        auto verify_qo = query_pragma_int(conn, "PRAGMA query_only", "Verify main query_only");
        if (!verify_qo || *verify_qo != 1)
            return {ReadSnapStatus::Error,
                    verify_qo
                        ? util::Error::make<Kind::DbError>("Main PRAGMA query_only verification failed")
                        : std::move(verify_qo.error())};
    }

    // BEGIN DEFERRED + 第一条实际读主库的 SELECT 取得 revision 并固定快照（共享绝对截止时间）
    std::int64_t pinned_revision = 0;
    bool first_attempt = true;
    while (true)
    {
        if (auto b = apply_remaining_busy(/*allow_zero_initial=*/first_attempt); !b)
        {
            if (has_budget && is_busy_err(b.error()))
                return {ReadSnapStatus::Busy, std::nullopt};
            return {ReadSnapStatus::Error, std::move(b.error())};
        }
        first_attempt = false;

        if (auto begun = exec_checked(conn, "BEGIN DEFERRED", "Read snapshot BEGIN DEFERRED");
            !begun)
        {
            if (has_budget && is_busy_err(begun.error()))
            {
                if (std::chrono::steady_clock::now() >= deadline)
                    return {ReadSnapStatus::Busy, std::nullopt};
                std::this_thread::yield();
                continue;
            }
            return {ReadSnapStatus::Error, std::move(begun.error())};
        }
        cleanup.own_tx = true;

        auto rev = read_revision_row_strict(conn);
        if (rev)
        {
            pinned_revision = *rev;
            break;
        }
        if (sqlite3_get_autocommit(conn) == 0)
            (void) sqlite3_exec(conn, "ROLLBACK", nullptr, nullptr, nullptr);
        cleanup.own_tx = false;

        if (has_budget && is_busy_err(rev.error()))
        {
            if (std::chrono::steady_clock::now() >= deadline)
                return {ReadSnapStatus::Busy, std::nullopt};
            std::this_thread::yield();
            continue;
        }
        return {ReadSnapStatus::Error, std::move(rev.error())};
    }

    // 进入只读回调：登记线程内活跃读者防重入，正常/早退/异常均触发 ReadCleanupGuard
    util::Result<void> cb_res;
    {
        detail::ScopedActiveReader active_reader(this);
        ReadSnapshot snapshot(conn, pinned_revision, open_epoch_, deadline);
        cb_res = fn(snapshot);
    }

    cleanup.finish();

    if (!cb_res)
    {
        if (has_budget && is_busy_err(cb_res.error()) &&
            std::chrono::steady_clock::now() >= deadline)
            return {ReadSnapStatus::Busy, std::nullopt};
        return {ReadSnapStatus::Error, std::move(cb_res.error())};
    }
    if (cleanup.cleanup_error)
        return {ReadSnapStatus::Error, std::move(*cleanup.cleanup_error)};
    return {ReadSnapStatus::Ok, std::nullopt};
}

const std::string& Database::instance_id()
{
    static const auto id = [] {
        unsigned char bytes[16];
        sqlite3_randomness(sizeof bytes, bytes);
        constexpr char hex[] = "0123456789abcdef";
        std::string value;
        value.reserve(32);
        for (const unsigned char byte : bytes)
        {
            value += hex[byte >> 4];
            value += hex[byte & 15];
        }
        return value;
    }();
    return id;
}

void Database::set_data_observer(DataRevision::Observer observer)
{
    data_revision_.set_observer(std::move(observer));
}

void Database::InflightOperationGuard::release() noexcept
{
    if (!owner_)
        return;
    Database* db = std::exchange(owner_, nullptr);
    std::string id = std::move(operation_id_);
    operation_id_.clear();
    std::lock_guard lock(db->inflight_ops_mutex_);
    db->inflight_operation_ids_.erase(id);
}

std::optional<Database::InflightOperationGuard> Database::try_claim_operation(
    const std::string& operation_id)
{
    if (operation_id.empty())
        return std::nullopt;
    // 先在锁外完成字符串副本分配，确保插入集合后构造守卫为 noexcept，不因 bad_alloc 永久占住 ID
    std::string guard_copy = operation_id;
    std::lock_guard lock(inflight_ops_mutex_);
    auto [it, inserted] = inflight_operation_ids_.insert(operation_id);
    if (!inserted)
        return std::nullopt;
    return InflightOperationGuard(this, std::move(guard_copy));
}

bool Database::StagedRunGuard::try_enter_commit() noexcept
{
    if (!owner_ || !state_)
        return false;
    std::lock_guard lock(owner_->staged_gate_mutex_);
    if (state_->cancel_requested.load(std::memory_order_acquire))
        return false;
    state_->in_commit = true;
    return true;
}

void Database::StagedRunGuard::enter_commit_forced() noexcept
{
    if (!owner_ || !state_)
        return;
    std::lock_guard lock(owner_->staged_gate_mutex_);
    state_->in_commit = true;
}

void Database::StagedRunGuard::release() noexcept
{
    if (!owner_)
        return;
    Database* db = std::exchange(owner_, nullptr);
    {
        std::lock_guard lock(db->staged_gate_mutex_);
        db->active_staged_runs_.erase(it_);
    }
    state_.reset();
    db->staged_gate_cv_.notify_all();
}

std::optional<Database::StagedRunGuard> Database::try_enter_staged_run()
{
    auto state = std::make_shared<ActiveStagedRun>();
    std::lock_guard lock(staged_gate_mutex_);
    if (staged_reset_blocked_)
        return std::nullopt;
    auto it = active_staged_runs_.insert(active_staged_runs_.end(), state);
    return StagedRunGuard(this, it, std::move(state));
}

bool Database::begin_staged_reset_drain(std::optional<std::chrono::milliseconds> timeout)
{
    if (!timeout)
        return begin_staged_reset_drain_until(std::nullopt);
    return begin_staged_reset_drain_until(std::chrono::steady_clock::now() + *timeout);
}

bool Database::begin_staged_reset_drain_until(
    std::optional<std::chrono::steady_clock::time_point> deadline)
{
    std::unique_lock lock(staged_gate_mutex_);
    staged_reset_blocked_ = true;
    for (auto& run : active_staged_runs_)
    {
        if (run && !run->in_commit)
            run->cancel_requested.store(true, std::memory_order_release);
    }
    auto pred = [this] { return active_staged_runs_.empty(); };
    if (deadline)
    {
        if (!staged_gate_cv_.wait_until(lock, *deadline, pred))
        {
            staged_reset_blocked_ = false;
            lock.unlock();
            staged_gate_cv_.notify_all();
            return false;
        }
        return true;
    }
    staged_gate_cv_.wait(lock, pred);
    return true;
}

void Database::end_staged_reset_drain() noexcept
{
    {
        std::lock_guard lock(staged_gate_mutex_);
        staged_reset_blocked_ = false;
    }
    staged_gate_cv_.notify_all();
}

util::Result<std::unique_ptr<Database>> Database::open(
    const fs::path& path, std::optional<std::string> kicad_share_override)
{
    static std::atomic<std::uint64_t> next_open_epoch{1};
    auto db = std::unique_ptr<Database>(new Database());
    db->open_epoch_ = next_open_epoch.fetch_add(1, std::memory_order_relaxed);
    const std::string raw_utf8 = path_to_utf8(path);
    if (raw_utf8.empty())
        return std::unexpected(util::Error::make<Kind::DbError>("Database path cannot be empty"));

    const bool is_memory = (raw_utf8 == ":memory:");
    db->writer_state_.set_memory(is_memory);

    DbOrigin origin = DbOrigin::New;
    bool needs_native_rollback_recovery = false;

    if (is_memory)
    {
        db->path_ = fs::path(":memory:");
        origin = DbOrigin::Memory;
        const int rc = sqlite3_open_v2(
            ":memory:", &db->db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
        if (rc != SQLITE_OK)
            return std::unexpected(make_sqlite_error(db->db_, "sqlite3_open(:memory:)", rc));
    }
    else
    {
        std::error_code ec;
        fs::path abs_path = fs::absolute(path, ec);
        if (ec || abs_path.empty())
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Cannot resolve absolute database path: " + raw_utf8));
        abs_path = abs_path.lexically_normal();
        db->path_ = abs_path;

        const fs::file_status sym_st = fs::symlink_status(abs_path, ec);
        if (sym_st.type() == fs::file_type::not_found)
            ec.clear();
        if (ec)
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Cannot inspect database path: " + path_to_utf8(abs_path)));

        const bool existed_before_open = (sym_st.type() != fs::file_type::not_found);
        if (existed_before_open)
        {
            const fs::file_status target_st = fs::status(abs_path, ec);
            if (ec || !fs::is_regular_file(target_st))
                return std::unexpected(util::Error::make<Kind::DbError>(
                    "Database path is not a regular file: " + path_to_utf8(abs_path)));

            auto preflight = preflight_existing_file(abs_path);
            if (!preflight)
                return std::unexpected(preflight.error());

            if (preflight->kind == ProbeClass::Unknown)
            {
                return std::unexpected(util::Error::make<Kind::DbError>(
                    "Refusing to open unrecognized SQLite database: " + path_to_utf8(abs_path)));
            }
            origin = (preflight->kind == ProbeClass::Empty) ? DbOrigin::Empty : DbOrigin::KnownApp;
            needs_native_rollback_recovery = preflight->needs_native_rollback_recovery;
        }
        else
        {
            origin = DbOrigin::New;
            const fs::path parent = abs_path.parent_path();
            if (!parent.empty())
            {
                fs::create_directories(parent, ec);
                if (ec)
                    return std::unexpected(util::Error::make<Kind::DbError>(
                        "Cannot create database parent directory: " + path_to_utf8(parent)));
            }
        }

        const std::string abs_utf8 = path_to_utf8(abs_path);
        const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_PRIVATECACHE |
                          (existed_before_open ? 0 : SQLITE_OPEN_CREATE);
        const int rc = sqlite3_open_v2(abs_utf8.c_str(), &db->db_, flags, nullptr);
        if (rc != SQLITE_OK)
            return std::unexpected(make_sqlite_error(db->db_, "sqlite3_open_v2", rc));

        if (sqlite3_busy_timeout(db->db_, 5000) != SQLITE_OK)
            return std::unexpected(make_sqlite_error(db->db_, "sqlite3_busy_timeout"));

        // 对确认归属的带热回滚日志旧库：在未切 WAL 前触发 SQLite 原生恢复并重检归属
        if (needs_native_rollback_recovery)
        {
            auto rechecked = classify_schema(db->db_);
            if (!rechecked)
                return std::unexpected(rechecked.error());
            if (*rechecked != ProbeClass::KnownApp)
                return std::unexpected(util::Error::make<Kind::DbError>(
                    "Database ownership check failed after hot-journal recovery: " + abs_utf8));
        }

        // 仅已有且需升级的文件库在切换 WAL 与应用写入前做一次经独立校验的升级前备份
        if (origin == DbOrigin::KnownApp)
        {
            auto tables = read_user_tables(db->db_);
            if (!tables)
                return std::unexpected(tables.error());
            std::map<int, std::string> migs;
            if (tables->contains("schema_migrations"))
            {
                auto r = read_schema_migrations(db->db_);
                if (!r)
                    return std::unexpected(r.error());
                migs = std::move(*r);
            }
            if (auto valid = validate_registered_schema(db->db_, migs); !valid)
                return std::unexpected(valid.error());

            if (!migs.contains(kLatestSchemaVersion))
            {
                const fs::path backup_path = choose_unique_backup_path(abs_path);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
                auto backed = db->backup_to_locked(backup_path, deadline, nullptr,
                                                   /*verify_integrity=*/true);
                if (!backed)
                {
                    kforge::util::log_error{}("DB: pre-upgrade backup failed: {}",
                                              backed.error().format_message());
                    return std::unexpected(backed.error());
                }
                kforge::util::log_info{}("DB: pre-upgrade verified snapshot -> {}",
                                         path_to_utf8(backup_path));
            }
        }
    }

    if (auto configured = db->configure_connection(); !configured)
        return std::unexpected(configured.error());

    if (auto mig = db->run_migrations(origin, kicad_share_override); !mig)
        return std::unexpected(mig.error());

    return db;
}

util::Result<void> Database::configure_connection()
{
    if (sqlite3_get_autocommit(db_) == 0)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Connection configuration must run outside any transaction"));

    if (sqlite3_busy_timeout(db_, 5000) != SQLITE_OK)
        return std::unexpected(make_sqlite_error(db_, "sqlite3_busy_timeout"));

    if (auto fk = exec_checked(db_, "PRAGMA foreign_keys=ON", "Enable foreign_keys"); !fk)
        return fk;
    auto fk_read = query_pragma_int(db_, "PRAGMA foreign_keys", "Verify foreign_keys");
    if (!fk_read || *fk_read != 1)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "PRAGMA foreign_keys verification failed"));

    if (is_memory())
    {
        auto jm = query_pragma_text(db_, "PRAGMA journal_mode", "Read memory journal_mode");
        if (!jm)
            return std::unexpected(jm.error());
        journal_mode_ = to_lower_ascii(*jm);
        is_wal_ = false;
        auto sync = query_pragma_int(db_, "PRAGMA main.synchronous", "Read memory synchronous");
        if (!sync)
            return std::unexpected(sync.error());
        synchronous_mode_ = *sync;
        return {};
    }

    // 文件库请求 WAL，区分执行失败与确实返回受支持的非 WAL 模式
    auto jm = query_pragma_text(db_, "PRAGMA journal_mode=WAL", "Set journal_mode=WAL");
    if (!jm)
        return std::unexpected(jm.error());
    journal_mode_ = to_lower_ascii(*jm);
    if (journal_mode_.empty())
        return std::unexpected(
            util::Error::make<Kind::DbError>("PRAGMA journal_mode=WAL returned empty mode"));
    if (journal_mode_ == "wal")
    {
        is_wal_ = true;
    }
    else if (journal_mode_ == "delete" || journal_mode_ == "truncate" ||
             journal_mode_ == "persist" || journal_mode_ == "memory")
    {
        is_wal_ = false;
    }
    else
    {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Unsupported journal_mode returned by SQLite: " + journal_mode_));
    }

    // 请求 WAL 之后、首个迁移写入之前，显式设置 PRAGMA main.synchronous=FULL 并读回验证 (=2)
    if (auto sync_set = exec_checked(db_, "PRAGMA main.synchronous=FULL", "Set synchronous=FULL");
        !sync_set)
        return sync_set;
    auto sync_read = query_pragma_int(db_, "PRAGMA main.synchronous", "Verify synchronous=FULL");
    if (!sync_read)
        return std::unexpected(sync_read.error());
    if (*sync_read != 2)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "PRAGMA main.synchronous verification failed: expected FULL (2), got " +
            std::to_string(*sync_read)));
    synchronous_mode_ = *sync_read;
    // 在 TEMP 版本跟踪表/触发器建立前将临时存储设为 MEMORY，避免 SAVEPOINT 语句日志与 TEMP 脏表落盘；
    // 严格保持 main.synchronous=FULL 不降级。
    if (auto ts = exec_checked(db_, "PRAGMA temp_store=MEMORY", "Set temp_store=MEMORY"); !ts)
        return ts;
    auto ts_read = query_pragma_int(db_, "PRAGMA temp_store", "Verify temp_store=MEMORY");
    if (!ts_read || *ts_read != 2)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "PRAGMA temp_store verification failed: expected MEMORY (2)"));
    return {};
}

util::Result<void> Database::execute(const std::string& sql)
{
    if (detail::thread_has_active_reader(this))
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Nesting Database::execute inside an active read snapshot on the same Database is forbidden"));
    auto access = session();
    if (is_maintenance_or_control_sql(sql))
    {
        // 维护/控制入口仅允许单条 SQL，严禁借首词 PRAGMA 夹带后续 DML 绕过定版协议
        sqlite3_stmt* stmt = nullptr;
        const char* tail = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), static_cast<int>(sql.size()), &stmt, &tail) !=
            SQLITE_OK)
        {
            return std::unexpected(make_sqlite_error(db_, "SQL"));
        }
        if (tail && !is_whitespace_or_sql_comments_only(tail))
        {
            sqlite3_finalize(stmt);
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Maintenance/control execute only accepts a single SQL statement"));
        }
        if (access.writer_halted())
        {
            const std::string lower = to_lower_ascii(sql);
            if (lower.find("vacuum") != std::string::npos ||
                lower.find("reindex") != std::string::npos ||
                lower.find("analyze") != std::string::npos)
            {
                sqlite3_finalize(stmt);
                return std::unexpected(access.writer_halted_error());
            }
        }
        if (stmt)
        {
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
            {
            }
            if (rc != SQLITE_DONE)
            {
                auto err = make_sqlite_error(db_, "SQL", rc);
                sqlite3_finalize(stmt);
                return std::unexpected(std::move(err));
            }
            sqlite3_finalize(stmt);
        }
        return {};
    }

    if (auto begun = access.begin(); !begun)
        return begun;
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &err);
    if (rc != SQLITE_OK)
    {
        const int ext = sqlite3_extended_errcode(db_);
        std::string msg(err ? err : "unknown");
        sqlite3_free(err);
        (void) access.rollback();
        return std::unexpected(
            util::Error::make_with_sqlite_code<Kind::DbError>("SQL: " + msg, ext));
    }
    return access.commit();
}

util::Result<void> DataRevision::install(sqlite3* db)
{
    close();
    auto fail = [db] {
        return std::unexpected(make_sqlite_error(db, "Initialize data revision"));
    };
    constexpr auto init = "CREATE TEMP TABLE IF NOT EXISTS kforge_data_changes(value INTEGER NOT NULL);"
                          "DELETE FROM temp.kforge_data_changes;"
                          "INSERT INTO temp.kforge_data_changes VALUES (0);";
    if (sqlite3_exec(db, init, nullptr, nullptr, nullptr) != SQLITE_OK)
        return fail();

    // A temporary marker participates in SAVEPOINT and transaction rollback.
    // Only user data tables are tracked. Import bookkeeping and mutation logs do not
    // invalidate library snapshots, and an unchanged UPDATE leaves the marker alone.
    for (const std::string table : {"libraries", "component_libraries", "symbols", "footprints",
                                   "models_3d", "symbol_footprint_links", "footprint_model_links"})
    {
        const auto columns_sql = "SELECT name FROM pragma_table_info('" + table +
                                 "') WHERE name NOT IN ('created_at', 'updated_at')";
        sqlite3_stmt* columns = nullptr;
        if (sqlite3_prepare_v2(db, columns_sql.c_str(), -1, &columns, nullptr) != SQLITE_OK)
            return fail();
        std::string changed;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(columns)) == SQLITE_ROW)
        {
            const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(columns, 0));
            char* identifier = sqlite3_mprintf("\"%w\"", name);
            if (!changed.empty())
                changed += " OR ";
            changed += "OLD.";
            changed += identifier;
            changed += " IS NOT NEW.";
            changed += identifier;
            sqlite3_free(identifier);
        }
        sqlite3_finalize(columns);
        if (rc != SQLITE_DONE || changed.empty())
            return fail();

        for (const std::string operation : {"INSERT", "UPDATE", "DELETE"})
        {
            const auto drop =
                "DROP TRIGGER IF EXISTS temp.kforge_revision_" + table + "_" + operation;
            if (sqlite3_exec(db, drop.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
                return fail();
            auto trigger = "CREATE TEMP TRIGGER kforge_revision_" + table + "_" + operation +
                           " AFTER " + operation + " ON main." + table;
            if (operation == "UPDATE")
                trigger += " WHEN " + changed;
            trigger += " BEGIN UPDATE kforge_data_changes SET value = value + 1; END;";
            if (sqlite3_exec(db, trigger.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
                return fail();
        }
    }
    if (sqlite3_prepare_v2(db, "SELECT value FROM temp.kforge_data_changes", -1, &read_pending_,
                           nullptr) != SQLITE_OK)
        return fail();
    if (sqlite3_prepare_v2(db, "SELECT revision FROM main.kforge_data_revision WHERE id = 1", -1,
                           &read_main_rev_, nullptr) != SQLITE_OK)
    {
        close();
        return fail();
    }
    if (sqlite3_prepare_v2(
            db, "UPDATE main.kforge_data_revision SET revision = ?2 WHERE id = 1 AND revision = ?1",
            -1, &advance_main_rev_, nullptr) != SQLITE_OK)
    {
        close();
        return fail();
    }
    return {};
}

void DataRevision::close() noexcept
{
    sqlite3_finalize(std::exchange(read_pending_, nullptr));
    sqlite3_finalize(std::exchange(read_main_rev_, nullptr));
    sqlite3_finalize(std::exchange(advance_main_rev_, nullptr));
}

util::Result<int64_t> DataRevision::read_temp_marker(sqlite3* db) noexcept
{
    if (!read_pending_)
        return std::unexpected(
            util::Error::make<Kind::DbError>("TEMP revision tracker not initialized"));
    sqlite3_reset(read_pending_);
    const int rc = sqlite3_step(read_pending_);
    if (rc != SQLITE_ROW)
    {
        auto err = make_sqlite_error(db, "Read TEMP revision marker");
        sqlite3_reset(read_pending_);
        return std::unexpected(std::move(err));
    }
    const int64_t val = sqlite3_column_int64(read_pending_, 0);
    const int done_rc = sqlite3_step(read_pending_);
    sqlite3_reset(read_pending_);
    if (done_rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Read TEMP revision marker finish"));
    return val;
}

util::Result<int64_t> DataRevision::read_main_revision(sqlite3* db) noexcept
{
    if (!read_main_rev_)
        return std::unexpected(
            util::Error::make<Kind::DbError>("Main revision statement not initialized"));
    sqlite3_reset(read_main_rev_);
    const int rc = sqlite3_step(read_main_rev_);
    if (rc != SQLITE_ROW)
    {
        auto err = rc == SQLITE_DONE
                       ? util::Error::make<Kind::DbError>(
                             "Main kforge_data_revision row (id=1) is missing")
                       : make_sqlite_error(db, "Read main kforge_data_revision");
        sqlite3_reset(read_main_rev_);
        return std::unexpected(std::move(err));
    }
    if (sqlite3_column_type(read_main_rev_, 0) != SQLITE_INTEGER)
    {
        sqlite3_reset(read_main_rev_);
        return std::unexpected(
            util::Error::make<Kind::DbError>("Main kforge_data_revision value is not an integer"));
    }
    const int64_t val = sqlite3_column_int64(read_main_rev_, 0);
    const int done_rc = sqlite3_step(read_main_rev_);
    sqlite3_reset(read_main_rev_);
    if (done_rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Read main kforge_data_revision finish"));
    if (val < 0)
        return std::unexpected(
            util::Error::make<Kind::DbError>("Main kforge_data_revision value is negative"));
    return val;
}

util::Result<void> DataRevision::advance_main_revision(sqlite3* db, int64_t expected,
                                                       int64_t next) noexcept
{
    if (!advance_main_rev_)
        return std::unexpected(
            util::Error::make<Kind::DbError>("Advance revision statement not initialized"));
    sqlite3_reset(advance_main_rev_);
    sqlite3_clear_bindings(advance_main_rev_);
    if (sqlite3_bind_int64(advance_main_rev_, 1, expected) != SQLITE_OK ||
        sqlite3_bind_int64(advance_main_rev_, 2, next) != SQLITE_OK)
    {
        auto err = make_sqlite_error(db, "Advance main revision bind");
        sqlite3_reset(advance_main_rev_);
        sqlite3_clear_bindings(advance_main_rev_);
        return std::unexpected(std::move(err));
    }
    const int rc = sqlite3_step(advance_main_rev_);
    const int changes = sqlite3_changes(db);
    sqlite3_reset(advance_main_rev_);
    sqlite3_clear_bindings(advance_main_rev_);
    if (rc != SQLITE_DONE)
        return std::unexpected(make_sqlite_error(db, "Advance main revision step"));
    if (changes != 1)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Conditional main revision update expected 1 row, affected " +
            std::to_string(changes)));
    return {};
}

util::Result<void> Database::backup_to(const fs::path& path, std::chrono::milliseconds timeout,
                                       const std::atomic<bool>* cancel)
{
    const auto deadline = std::chrono::steady_clock::now() +
                          (timeout.count() > 0 ? timeout : std::chrono::milliseconds(1));
    std::unique_lock lock(mutex_, std::defer_lock);
    while (true)
    {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return std::unexpected(util::Error::make<Kind::DbError>("Backup cancelled"));
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                "SQLITE_BUSY Backup timed out waiting for database lock", SQLITE_BUSY));
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        const auto slice = std::min(std::chrono::milliseconds(20),
                                    std::max(remaining, std::chrono::milliseconds(1)));
        if (lock.try_lock_for(slice))
            break;
    }
    return backup_to_locked(path, deadline, cancel, /*verify_integrity=*/true);
}

util::Result<void> Database::backup_to_locked(const fs::path& path,
                                              std::chrono::steady_clock::time_point deadline,
                                              const std::atomic<bool>* cancel,
                                              bool verify_integrity)
{
    if (!db_)
        return std::unexpected(util::Error::make<Kind::DbError>("Backup: database not open"));
    if (cancel && cancel->load(std::memory_order_relaxed))
        return std::unexpected(util::Error::make<Kind::DbError>("Backup cancelled"));
    if (std::chrono::steady_clock::now() >= deadline)
        return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
            "SQLITE_BUSY Backup timed out before open", SQLITE_BUSY));

    // LOCKED 先排除自身写事务
    if (sqlite3_get_autocommit(db_) == 0)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Backup: cannot run while a write transaction is active on this connection"));

    const std::string raw_utf8 = path_to_utf8(path);
    if (raw_utf8.empty())
        return std::unexpected(util::Error::make<Kind::IoError>("Backup: empty target path"));

    std::error_code ec;
    fs::path abs_dest = fs::absolute(path, ec);
    if (ec || abs_dest.empty())
        return std::unexpected(
            util::Error::make<Kind::IoError>("Backup: invalid target path: " + raw_utf8));
    abs_dest = abs_dest.lexically_normal();

    const fs::path parent = abs_dest.parent_path();
    if (!parent.empty())
    {
        fs::create_directories(parent, ec);
        if (ec)
            return std::unexpected(util::Error::make<Kind::IoError>(
                "Backup: cannot create target directory: " + path_to_utf8(parent)));
    }

    const bool existed_before = fs::exists(abs_dest, ec);
    auto remove_failed_copy = [&]
    {
        if (!existed_before)
        {
            std::error_code rm_ec;
            fs::remove(abs_dest, rm_ec);
        }
    };

    const std::string dest_utf8 = path_to_utf8(abs_dest);
    sqlite3* dest = nullptr;
    if (sqlite3_open_v2(dest_utf8.c_str(), &dest, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK)
    {
        std::string message = dest ? sqlite3_errmsg(dest) : "cannot open backup target";
        if (dest)
            sqlite3_close(dest);
        remove_failed_copy();
        return std::unexpected(util::Error::make<Kind::IoError>("Backup open: " + message));
    }
    // 使用较短的底层 busy_timeout，让 steady_clock 截止时间与取消检查精准生效
    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now())
                            .count();
    sqlite3_busy_timeout(dest, static_cast<int>(std::clamp<int64_t>(rem_ms, 1, 50)));

    sqlite3_backup* backup = sqlite3_backup_init(dest, "main", db_, "main");
    if (backup == nullptr)
    {
        auto err = make_sqlite_error(dest, "Backup init");
        sqlite3_close(dest);
        remove_failed_copy();
        return std::unexpected(std::move(err));
    }

    int rc = SQLITE_OK;
    bool timed_out = false;
    bool cancelled = false;
    std::chrono::milliseconds backoff{10};
    int locked_retries = 0;

    while (true)
    {
        if (cancel && cancel->load(std::memory_order_relaxed))
        {
            cancelled = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            timed_out = true;
            break;
        }

        rc = sqlite3_backup_step(backup, 256);
        if (rc == SQLITE_DONE)
            break;
        if (rc == SQLITE_OK)
            continue;
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED)
        {
            if (rc == SQLITE_LOCKED && ++locked_retries > 20)
                break;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                timed_out = true;
                break;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            const auto sleep_for = std::min(backoff, std::max(remaining, std::chrono::milliseconds(1)));
            std::this_thread::sleep_for(sleep_for);
            backoff = std::min(backoff * 2, std::chrono::milliseconds(50));
            continue;
        }
        break;
    }

    // 成功 init 后保证 sqlite3_backup_finish 恰好调用一次
    const int finish_rc = sqlite3_backup_finish(backup);
    backup = nullptr;
    const int dest_ext = sqlite3_extended_errcode(dest);
    const std::string dest_msg = sqlite3_errmsg(dest) ? sqlite3_errmsg(dest) : "unknown";
    const int close_rc = sqlite3_close(dest);
    dest = nullptr;

    if (cancelled)
    {
        remove_failed_copy();
        return std::unexpected(util::Error::make<Kind::DbError>("Backup cancelled"));
    }
    if (timed_out)
    {
        remove_failed_copy();
        return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
            "SQLITE_BUSY Backup timed out: " + dest_msg, dest_ext));
    }
    if (rc != SQLITE_DONE || finish_rc != SQLITE_OK || close_rc != SQLITE_OK)
    {
        remove_failed_copy();
        return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
            "Backup failed (step=" + std::to_string(rc) + ", finish=" + std::to_string(finish_rc) +
                ", close=" + std::to_string(close_rc) + "): " + dest_msg,
            dest_ext));
    }

    if (verify_integrity)
    {
        if (cancel && cancel->load(std::memory_order_relaxed))
        {
            remove_failed_copy();
            return std::unexpected(util::Error::make<Kind::DbError>("Backup cancelled"));
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            remove_failed_copy();
            return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                "SQLITE_BUSY Backup timed out before verification", SQLITE_BUSY));
        }

        auto src_tables = read_user_tables(db_);
        if (!src_tables)
        {
            remove_failed_copy();
            return std::unexpected(src_tables.error());
        }

        sqlite3* verify_db = nullptr;
        const int vopen = sqlite3_open_v2(dest_utf8.c_str(), &verify_db, SQLITE_OPEN_READONLY, nullptr);
        if (vopen != SQLITE_OK)
        {
            auto err = make_sqlite_error(verify_db, "Backup verify open", vopen);
            if (verify_db)
                sqlite3_close(verify_db);
            remove_failed_copy();
            return std::unexpected(std::move(err));
        }

        const auto verify_rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       deadline - std::chrono::steady_clock::now())
                                       .count();
        if (verify_rem_ms <= 0)
        {
            sqlite3_close(verify_db);
            remove_failed_copy();
            return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                "SQLITE_BUSY Backup timed out during verification", SQLITE_BUSY));
        }
        sqlite3_busy_timeout(verify_db, static_cast<int>(std::clamp<int64_t>(verify_rem_ms, 1, 2000)));

        struct VerifyBudget
        {
            std::chrono::steady_clock::time_point deadline;
            const std::atomic<bool>* cancel = nullptr;
            bool cancelled = false;
            bool timed_out = false;
        } budget{deadline, cancel, false, false};

        sqlite3_progress_handler(
            verify_db, 512,
            [](void* ctx) -> int
            {
                auto* b = static_cast<VerifyBudget*>(ctx);
                if (b->cancel && b->cancel->load(std::memory_order_relaxed))
                {
                    b->cancelled = true;
                    return 1;
                }
                if (std::chrono::steady_clock::now() >= b->deadline)
                {
                    b->timed_out = true;
                    return 1;
                }
                return 0;
            },
            &budget);

        auto integrity = query_pragma_text(verify_db, "PRAGMA integrity_check", "Backup integrity_check");
        auto dst_tables = integrity ? read_user_tables(verify_db)
                                    : util::Result<std::set<std::string>>(std::unexpected(integrity.error()));
        sqlite3_progress_handler(verify_db, 0, nullptr, nullptr);
        const int vclose = sqlite3_close(verify_db);

        if (budget.cancelled || (cancel && cancel->load(std::memory_order_relaxed)))
        {
            remove_failed_copy();
            return std::unexpected(util::Error::make<Kind::DbError>("Backup cancelled"));
        }
        if (budget.timed_out || std::chrono::steady_clock::now() >= deadline)
        {
            remove_failed_copy();
            return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                "SQLITE_BUSY Backup timed out during verification", SQLITE_BUSY));
        }
        if (!integrity || to_lower_ascii(*integrity) != "ok" || !dst_tables ||
            *dst_tables != *src_tables || vclose != SQLITE_OK)
        {
            remove_failed_copy();
            std::string reason = !integrity
                                     ? integrity.error().format_message()
                                     : (to_lower_ascii(*integrity) != "ok"
                                            ? ("integrity_check=" + *integrity)
                                            : (!dst_tables ? dst_tables.error().format_message()
                                                           : "schema table mismatch or close error"));
            return std::unexpected(
                util::Error::make<Kind::DbError>("Backup verification failed: " + reason));
        }
    }

    return {};
}

util::Result<void> Database::run_startup_maintenance(
    const std::optional<std::string>& kicad_share_override)
{
    auto sess = session();
    if (auto begun = sess.begin(); !begun)
        return begun;
    const bool upgrading = schema_version_ < kLatestSchemaVersion;
    if (upgrading)
    {
        if (auto r = drop_redundant_indexes(db_); !r)
        {
            (void) sess.rollback();
            return r;
        }
    }
    if (auto applied = apply_official_protection_and_default_library(db_, kicad_share_override);
        !applied)
    {
        (void) sess.rollback();
        return applied;
    }
    if (upgrading)
    {
        if (auto r = register_and_verify_schema(db_); !r)
        {
            (void) sess.rollback();
            return r;
        }
    }
    if (auto committed = sess.commit(); !committed)
        return committed;
    schema_version_ = kLatestSchemaVersion;
    // 启动修正完成且开放服务前同步已通知水位，确保启动期不发 SSE
    data_revision_.init_mirror(data_revision_.value());
    return {};
}

util::Result<void> Database::run_migrations(DbOrigin origin,
                                            const std::optional<std::string>& kicad_share_override)
{
    // 情况 1：新库 / 空库 / 内存库 —— 单事务建最终表、种子、版本 0、外键核验
    if (origin == DbOrigin::Memory || origin == DbOrigin::New || origin == DbOrigin::Empty)
    {
        if (auto begun = exec_checked(db_, "BEGIN IMMEDIATE", "Schema init BEGIN"); !begun)
            return begun;
        auto rollback_fail = [&](util::Error err) -> util::Result<void>
        {
            if (sqlite3_get_autocommit(db_) == 0)
                (void) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            return std::unexpected(std::move(err));
        };

        for (const char* sql : kFinalSchemaStatements)
        {
            if (auto r = exec_checked(db_, sql, "Schema init"); !r)
                return rollback_fail(r.error());
        }
        if (auto r = exec_checked(db_, "INSERT INTO kforge_data_revision(id,revision) VALUES(1,0)",
                                  "Seed kforge_data_revision");
            !r)
            return rollback_fail(r.error());
        if (auto r = install_link_tracking(db_); !r)
            return rollback_fail(r.error());
        if (auto r = apply_official_protection_and_default_library(db_, kicad_share_override); !r)
            return rollback_fail(r.error());
        if (auto r = register_and_verify_schema(db_); !r)
            return rollback_fail(r.error());
        if (auto committed = exec_checked(db_, "COMMIT", "Schema init COMMIT"); !committed)
            return rollback_fail(committed.error());

        schema_version_ = kLatestSchemaVersion;
        data_revision_.init_mirror(0);
        if (auto tracking = data_revision_.install(db_); !tracking)
            return tracking;
        kforge::util::log_info{}("DB: schema initialized successfully (v{})", schema_version_);
        return {};
    }

    // 情况 2：已有应用库 —— 先校验已登记历史版本，再区分已有持久化业务版本（v6+）与早期旧库
    auto tables = read_user_tables(db_);
    if (!tables)
        return std::unexpected(tables.error());
    std::map<int, std::string> migs;
    if (tables->contains("schema_migrations"))
    {
        auto r = read_schema_migrations(db_);
        if (!r)
            return std::unexpected(r.error());
        migs = std::move(*r);
    }

    if (auto valid = validate_registered_schema(db_, migs); !valid)
        return valid;

    if (migs.contains(6))
    {
        auto rev = read_revision_row_strict(db_);
        if (!rev)
            return std::unexpected(rev.error());
        schema_version_ = migs.rbegin()->first;
        data_revision_.init_mirror(*rev);
        if (auto tracking = data_revision_.install(db_); !tracking)
            return tracking;
        if (auto maint = run_startup_maintenance(kicad_share_override); !maint)
            return maint;
        kforge::util::log_info{}("DB: opened v{} at revision {}", schema_version_, data_version());
        return {};
    }

    const bool had_source_key_col = [&]
    {
        auto cols = read_table_columns(db_, "libraries");
        return cols && find_column(*cols, "source_key") != nullptr;
    }();
    const bool need_a03_backfill = !migs.contains(5) || !had_source_key_col;
    const bool need_libraries_rebuild = libraries_needs_fk_rebuild(db_);

    // 如需表重建以补齐历史外键，只能在迁移事务外临时关闭外键并由 RAII 复原
    struct ForeignKeyRestoreGuard
    {
        sqlite3* db = nullptr;
        bool disabled = false;
        util::Result<void> restore()
        {
            if (!disabled || !db)
                return {};
            disabled = false;
            if (auto r = exec_checked(db, "PRAGMA foreign_keys=ON", "Restore foreign_keys=ON"); !r)
                return r;
            auto v = query_pragma_int(db, "PRAGMA foreign_keys", "Verify restored foreign_keys");
            if (!v || *v != 1)
                return std::unexpected(
                    util::Error::make<Kind::DbError>("Failed to restore PRAGMA foreign_keys=ON"));
            return {};
        }
        ~ForeignKeyRestoreGuard()
        {
            if (disabled && db)
                (void) sqlite3_exec(db, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
        }
    } fk_guard{db_, false};

    if (need_libraries_rebuild)
    {
        if (auto r = exec_checked(db_, "PRAGMA foreign_keys=OFF", "Temporarily disable foreign_keys");
            !r)
            return r;
        auto v = query_pragma_int(db_, "PRAGMA foreign_keys", "Verify foreign_keys=OFF");
        if (!v || *v != 0)
            return std::unexpected(
                util::Error::make<Kind::DbError>("Could not disable foreign_keys for table rebuild"));
        fk_guard.disabled = true;
    }

    if (auto begun = exec_checked(db_, "BEGIN IMMEDIATE", "Upgrade BEGIN"); !begun)
        return begun;

    auto rollback_upgrade = [&](util::Error err) -> util::Result<void>
    {
        if (sqlite3_get_autocommit(db_) == 0)
            (void) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        (void) fk_guard.restore();
        return std::unexpected(std::move(err));
    };

    // 1. 建齐缺失表（对已有表为 no-op，新表直接用最终定义）
    for (const char* sql : kFinalSchemaStatements)
    {
        // 索引稍后在补完历史列后创建，避免对缺列旧表建索引报错
        if (std::strstr(sql, "CREATE TABLE") != nullptr)
        {
            if (auto r = exec_checked(db_, sql, "Upgrade CREATE TABLE"); !r)
                return rollback_upgrade(r.error());
        }
    }

    // 2. 逐项检查历史补列
    auto ensure_column = [&](const char* table, const char* col, const char* col_def) -> util::Result<void>
    {
        auto cols = read_table_columns(db_, table);
        if (!cols)
            return std::unexpected(cols.error());
        if (find_column(*cols, col))
            return {};
        char* sql = sqlite3_mprintf("ALTER TABLE \"%w\" ADD COLUMN \"%w\" %s", table, col, col_def);
        auto res = exec_checked(db_, sql, "Upgrade ALTER TABLE");
        sqlite3_free(sql);
        return res;
    };

    if (auto r = ensure_column("symbols", "Kicad_Forge_ID", "TEXT DEFAULT ''"); !r)
        return rollback_upgrade(r.error());
    if (auto r = ensure_column("symbols", "Pre_Kicad_Forge_ID", "TEXT DEFAULT ''"); !r)
        return rollback_upgrade(r.error());
    if (auto r = ensure_column("component_libraries", "locked", "INTEGER DEFAULT 0"); !r)
        return rollback_upgrade(r.error());
    if (auto r = ensure_column("component_libraries", "protected", "INTEGER DEFAULT 0"); !r)
        return rollback_upgrade(r.error());
    if (auto r = ensure_column("footprints", "source_key", "TEXT"); !r)
        return rollback_upgrade(r.error());
    if (auto r = ensure_column("footprints", "footprint_lib_name", "TEXT DEFAULT ''"); !r)
        return rollback_upgrade(r.error());

    // 3. 核对 libraries.component_library_id：仅把无归属空串转 NULL，无法解释的悬空引用报错中止
    auto lib_cols_now = read_table_columns(db_, "libraries");
    if (!lib_cols_now)
        return rollback_upgrade(lib_cols_now.error());
    const bool lib_has_cl_id = find_column(*lib_cols_now, "component_library_id") != nullptr;
    const bool lib_has_source_key = find_column(*lib_cols_now, "source_key") != nullptr;

    if (lib_has_cl_id)
    {
        sqlite3_stmt* dangling = nullptr;
        const char* check_sql =
            "SELECT id, component_library_id FROM libraries "
            "WHERE component_library_id IS NOT NULL AND component_library_id <> '' "
            "AND component_library_id NOT IN (SELECT id FROM component_libraries)";
        if (sqlite3_prepare_v2(db_, check_sql, -1, &dangling, nullptr) != SQLITE_OK)
            return rollback_upgrade(make_sqlite_error(db_, "Check dangling component_library_id"));
        std::vector<std::string> bad_refs;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(dangling)) == SQLITE_ROW)
        {
            const auto* lid = reinterpret_cast<const char*>(sqlite3_column_text(dangling, 0));
            const auto* clid = reinterpret_cast<const char*>(sqlite3_column_text(dangling, 1));
            if (bad_refs.size() < 8)
                bad_refs.push_back(std::string(lid ? lid : "?") + "->" + (clid ? clid : "?"));
        }
        sqlite3_finalize(dangling);
        if (rc != SQLITE_DONE)
            return rollback_upgrade(make_sqlite_error(db_, "Check dangling component_library_id step"));
        if (!bad_refs.empty())
        {
            std::string joined;
            for (const auto& item : bad_refs)
            {
                if (!joined.empty()) joined += ", ";
                joined += item;
            }
            return rollback_upgrade(util::Error::make<Kind::DbError>(
                "Upgrade aborted: unexplained dangling libraries.component_library_id references: " +
                joined));
        }
    }

    // 4. 如需补齐 libraries 外键/DEFAULT NULL，按 SQLite 表重建步骤保留 UUID、子表、额外索引/触发器与业务规则
    std::vector<UserSchemaObject> preserved_library_objects;
    if (need_libraries_rebuild)
    {
        // 重建前用 PRAGMA table_xinfo 核对全量列（含生成列/隐藏列），存在白名单外额外列立即中止防静默丢列
        auto lib_xcols = read_table_xcolumns(db_, "libraries");
        if (!lib_xcols)
            return rollback_upgrade(lib_xcols.error());
        static const std::set<std::string> kAllowedLibraryCols = {
            "id", "name", "file_path", "component_library_id",
            "description", "created_at", "updated_at", "source_key"};
        std::vector<std::string> unexpected_cols;
        for (const auto& xc : *lib_xcols)
        {
            const std::string lname = to_lower_ascii(xc.name);
            if (xc.hidden != 0 || !kAllowedLibraryCols.contains(lname))
            {
                unexpected_cols.push_back(xc.name + (xc.hidden != 0 ? "(generated/hidden)" : ""));
            }
        }
        if (!unexpected_cols.empty())
        {
            std::string joined;
            for (const auto& c : unexpected_cols)
            {
                if (!joined.empty()) joined += ", ";
                joined += c;
            }
            return rollback_upgrade(util::Error::make<Kind::DbError>(
                "Upgrade aborted: libraries table contains unexpected columns that would be lost on rebuild: " +
                joined));
        }

        auto all_objs = read_user_objects(db_);
        if (!all_objs)
            return rollback_upgrade(all_objs.error());
        for (const auto& obj : *all_objs)
        {
            if (obj.tbl_name != "libraries")
                continue;
            if (obj.type != "index" && obj.type != "trigger")
                continue;
            // uq_libraries_source_key 将由步骤 5 以权威定义重建；其余自定义索引/触发器完整保留
            if (obj.type == "index" && obj.name == "uq_libraries_source_key")
                continue;
            if (obj.sql.empty())
            {
                return rollback_upgrade(util::Error::make<Kind::DbError>(
                    "Upgrade aborted: cannot preserve libraries " + obj.type + " '" + obj.name +
                    "' without DDL"));
            }
            preserved_library_objects.push_back(obj);
        }

        const char* create_rebuild = R"SQL(CREATE TABLE libraries_kforge_rebuild (
            id TEXT PRIMARY KEY, name TEXT NOT NULL, file_path TEXT NOT NULL,
            component_library_id TEXT DEFAULT NULL REFERENCES component_libraries(id) ON DELETE SET DEFAULT,
            description TEXT DEFAULT '', created_at TEXT DEFAULT (datetime('now')),
            updated_at TEXT DEFAULT (datetime('now')),
            source_key TEXT
        ))SQL";
        if (auto r = exec_checked(db_, create_rebuild, "Rebuild libraries create"); !r)
            return rollback_upgrade(r.error());

        const std::string cl_expr =
            lib_has_cl_id ? "CASE WHEN component_library_id = '' THEN NULL ELSE component_library_id END"
                          : "NULL";
        const std::string sk_expr = lib_has_source_key ? "source_key" : "NULL";
        const std::string copy_sql =
            "INSERT INTO libraries_kforge_rebuild(id,name,file_path,component_library_id,"
            "description,created_at,updated_at,source_key) "
            "SELECT id, name, file_path, " + cl_expr +
            ", COALESCE(description,''), COALESCE(created_at, datetime('now')), "
            "COALESCE(updated_at, datetime('now')), " + sk_expr + " FROM libraries";
        if (auto r = exec_checked(db_, copy_sql.c_str(), "Rebuild libraries copy"); !r)
            return rollback_upgrade(r.error());
        if (auto r = exec_checked(db_, "DROP TABLE libraries", "Rebuild libraries drop"); !r)
            return rollback_upgrade(r.error());
        if (auto r = exec_checked(db_, "ALTER TABLE libraries_kforge_rebuild RENAME TO libraries",
                                  "Rebuild libraries rename");
            !r)
            return rollback_upgrade(r.error());
    }
    else
    {
        if (!lib_has_source_key)
        {
            if (auto r = ensure_column("libraries", "source_key", "TEXT"); !r)
                return rollback_upgrade(r.error());
        }
        if (auto r = exec_checked(
                db_,
                "UPDATE libraries SET component_library_id = NULL WHERE component_library_id = ''",
                "Normalize unassigned empty component_library_id");
            !r)
            return rollback_upgrade(r.error());
    }

    // 5. 建齐所有索引，清理定义相符的 5 个历史冗余左前缀/重复索引，并恢复表重建前挂在 libraries 上的额外索引与触发器
    for (const char* sql : kFinalSchemaStatements)
    {
        if (std::strstr(sql, "CREATE ") != nullptr && std::strstr(sql, "INDEX ") != nullptr)
        {
            if (auto r = exec_checked(db_, sql, "Upgrade CREATE INDEX"); !r)
                return rollback_upgrade(r.error());
        }
    }
    if (auto r = drop_redundant_indexes(db_); !r)
        return rollback_upgrade(r.error());
    for (const auto& obj : preserved_library_objects)
    {
        if (auto r = exec_checked(db_, obj.sql.c_str(),
                                  ("Rebuild libraries restore " + obj.type + " " + obj.name).c_str());
            !r)
            return rollback_upgrade(r.error());
    }

    // 6. 清理历史死表与一次性关系去重（不再在每次打开时重复执行）
    if (auto r = exec_checked(db_, "DROP TABLE IF EXISTS classification_rules",
                              "Drop legacy classification_rules");
        !r)
        return rollback_upgrade(r.error());
    if (auto r = exec_checked(db_, "DROP TABLE IF EXISTS classification_history",
                              "Drop legacy classification_history");
        !r)
        return rollback_upgrade(r.error());
    if (auto r = exec_checked(
            db_,
            "DELETE FROM symbol_footprint_links WHERE id NOT IN ("
            "SELECT MIN(id) FROM symbol_footprint_links GROUP BY symbol_id, footprint_id)",
            "Dedup symbol_footprint_links");
        !r)
        return rollback_upgrade(r.error());
    if (auto r = exec_checked(
            db_,
            "DELETE FROM footprint_model_links WHERE id NOT IN ("
            "SELECT MIN(id) FROM footprint_model_links GROUP BY footprint_id, model_id)",
            "Dedup footprint_model_links");
        !r)
        return rollback_upgrade(r.error());

    // 7. A03 回填（严格检查每一步 SQL，缺文件/重复来源保留原报告）
    std::optional<SourceKeyBackfill> a03_report;
    if (need_a03_backfill)
    {
        auto bf = backfill_source_keys(db_);
        if (!bf)
            return rollback_upgrade(bf.error());
        a03_report = std::move(*bf);
    }

    // 8. 种子化主库版本表（升级后以 0 为基准）、安装 link tracking、更新官方保护与默认库、登记迁移 1..6
    {
        sqlite3_stmt* cnt_stmt = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM kforge_data_revision", -1, &cnt_stmt,
                               nullptr) != SQLITE_OK)
            return rollback_upgrade(make_sqlite_error(db_, "Check kforge_data_revision count"));
        int rev_rows = -1;
        if (sqlite3_step(cnt_stmt) == SQLITE_ROW)
            rev_rows = sqlite3_column_int(cnt_stmt, 0);
        sqlite3_finalize(cnt_stmt);
        if (rev_rows == 0)
        {
            if (auto r = exec_checked(db_,
                                      "INSERT INTO kforge_data_revision(id,revision) VALUES(1,0)",
                                      "Seed kforge_data_revision");
                !r)
                return rollback_upgrade(r.error());
            if (sqlite3_changes(db_) != 1)
                return rollback_upgrade(util::Error::make<Kind::DbError>(
                    "Seed kforge_data_revision failed to insert baseline row"));
        }
    }
    if (auto r = read_revision_row_strict(db_); !r)
        return rollback_upgrade(r.error());
    if (auto r = install_link_tracking(db_); !r)
        return rollback_upgrade(r.error());
    if (auto r = apply_official_protection_and_default_library(db_, kicad_share_override); !r)
        return rollback_upgrade(r.error());
    if (auto r = register_and_verify_schema(db_); !r)
        return rollback_upgrade(r.error());

    if (auto committed = exec_checked(db_, "COMMIT", "Upgrade COMMIT"); !committed)
        return rollback_upgrade(committed.error());

    if (auto restored = fk_guard.restore(); !restored)
        return restored;

    if (a03_report)
    {
        kforge::util::log_info{}("DB: source_key backfill — libraries {} keyed / {} "
                                 "unresolved, footprints {} keyed / {} unresolved",
                                 a03_report->libraries_keyed, a03_report->libraries_unresolved,
                                 a03_report->footprints_keyed, a03_report->footprints_unresolved);
        if (!is_memory())
            write_conflict_report(path_, *a03_report);
    }

    auto rev = read_revision_row_strict(db_);
    if (!rev)
        return std::unexpected(rev.error());
    schema_version_ = kLatestSchemaVersion;
    data_revision_.init_mirror(*rev);
    if (auto tracking = data_revision_.install(db_); !tracking)
        return tracking;
    kforge::util::log_info{}("DB: upgraded to v{} cleanly (revision={})", schema_version_, *rev);
    return {};
}

}  // namespace kforge::storage
