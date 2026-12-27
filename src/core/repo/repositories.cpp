#include "core/repo/repositories.h"
#include "core/model/type_registry.h"

#include <algorithm>
#include <filesystem>
#include <random>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>


namespace kforge::storage {
using Kind = util::Error::Kind;

namespace detail {
void finalize_reusable_stmt(sqlite3_stmt* stmt) noexcept {
    if (stmt != nullptr) {
        sqlite3_finalize(stmt);
    }
}
}  // namespace detail

// ============================================================
// Internal helpers
// ============================================================

static util::Error make_repo_sqlite_error(sqlite3* db, const std::string& context) {
    const int ext = db ? sqlite3_extended_errcode(db) : SQLITE_ERROR;
    const char* msg = db ? sqlite3_errmsg(db) : "no connection";
    return util::Error::make_with_sqlite_code<Kind::DbError>(
        context + ": " + (msg ? msg : "unknown"), ext);
}

/// 同一连接、同线程、同一显式事务内的语句租约；任何退出路径（成功、部分绑定失败、
/// step 失败）均调用 sqlite3_reset + sqlite3_clear_bindings，不覆盖/不重复计入首因。
class StmtLease {
public:
    StmtLease(sqlite3* db, DbSession* session, detail::ReusableStmt& slot, const char* sql,
              bool allow_reuse)
        : db_(db) {
        const std::uint64_t cur_tx =
            (allow_reuse && session && session->in_transaction()) ? session->tx_id() : 0;
        if (cur_tx != 0) {
            if (slot.stmt != nullptr && slot.tx_id == cur_tx) {
                stmt_ = slot.stmt;
                reused_ = true;
                return;
            }
            slot.reset();
            if (sqlite3_prepare_v2(db_, sql, -1, &slot.stmt, nullptr) == SQLITE_OK) {
                slot.tx_id = cur_tx;
                stmt_ = slot.stmt;
                reused_ = true;
            }
        } else {
            slot.reset();
            if (sqlite3_prepare_v2(db_, sql, -1, &local_, nullptr) == SQLITE_OK) {
                stmt_ = local_;
            }
        }
    }

    ~StmtLease() noexcept {
        if (reused_ && stmt_ != nullptr) {
            (void)sqlite3_reset(stmt_);
            (void)sqlite3_clear_bindings(stmt_);
        } else if (local_ != nullptr) {
            sqlite3_finalize(local_);
            local_ = nullptr;
        }
    }

    StmtLease(const StmtLease&) = delete;
    StmtLease& operator=(const StmtLease&) = delete;

    sqlite3_stmt* get() const noexcept { return stmt_; }
    operator sqlite3_stmt*() const noexcept { return stmt_; }
    explicit operator bool() const noexcept { return stmt_ != nullptr; }

private:
    sqlite3* db_{nullptr};
    sqlite3_stmt* local_{nullptr};
    sqlite3_stmt* stmt_{nullptr};
    bool reused_{false};
};

/// RAII wrapper for sqlite3_stmt that finalises on scope exit.
class ScopedStmt {
public:
    ScopedStmt() = default;
    ~ScopedStmt() { reset(); }

    ScopedStmt(const ScopedStmt&) = delete;
    ScopedStmt& operator=(const ScopedStmt&) = delete;
    ScopedStmt(ScopedStmt&& other) noexcept
        : stmt_(other.stmt_) { other.stmt_ = nullptr; }
    ScopedStmt& operator=(ScopedStmt&& other) noexcept {
        if (this != &other) { reset(); stmt_ = other.stmt_; other.stmt_ = nullptr; }
        return *this;
    }

    sqlite3_stmt* get() const { return stmt_; }
    sqlite3_stmt** ref() { reset(); return &stmt_; }

    operator sqlite3_stmt*() const { return stmt_; }
    explicit operator bool() const { return stmt_ != nullptr; }

private:
    void reset() { if (stmt_ != nullptr) { sqlite3_finalize(stmt_); stmt_ = nullptr; } }
    sqlite3_stmt* stmt_ = nullptr;
};

/// Safely read a TEXT column; NULL becomes empty string.
inline std::string col_text(sqlite3_stmt* stmt, int idx) {
    const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
    return txt ? std::string(txt) : std::string();
}

inline int col_int(sqlite3_stmt* stmt, int idx) {
    return sqlite3_column_int(stmt, idx);
}

// UTF-8 路径转换复用 core/db/source_key.h 中的 path_from_utf8 / path_to_utf8。

inline double col_double(sqlite3_stmt* stmt, int idx) {
    return sqlite3_column_double(stmt, idx);
}

/// Generate a random UUID v4 string: "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx"
static std::string make_uuid() {
    static std::random_device rd;
    static std::mt19937_64 gen(rd());
    static std::uniform_int_distribution<int> dist(0, 15);
    static const char hex[] = "0123456789abcdef";

    std::string uuid;
    uuid.reserve(36);

    for (int i = 0; i < 8; ++i)  uuid += hex[dist(gen)];
    uuid += '-';
    for (int i = 0; i < 4; ++i)  uuid += hex[dist(gen)];
    uuid += '-';
    uuid += '4';  // version 4
    for (int i = 0; i < 3; ++i)  uuid += hex[dist(gen)];
    uuid += '-';
    uuid += hex[8 + dist(gen) % 4];  // variant (8/9/a/b)
    for (int i = 0; i < 3; ++i)  uuid += hex[dist(gen)];
    uuid += '-';
    for (int i = 0; i < 12; ++i) uuid += hex[dist(gen)];

    return uuid;
}

/// Bind a TEXT parameter; returns true on SQLITE_OK, keeps SQLITE_TRANSIENT.
static inline bool bind_text(sqlite3_stmt* stmt, int idx, const std::string& val) {
    return sqlite3_bind_text(stmt, idx, val.c_str(), static_cast<int>(val.size()),
                             SQLITE_TRANSIENT) == SQLITE_OK;
}

static inline bool bind_text_nullable(sqlite3_stmt* stmt, int idx,
                                      const std::string& val) {
    if (val.empty())
        return sqlite3_bind_null(stmt, idx) == SQLITE_OK;
    return sqlite3_bind_text(stmt, idx, val.c_str(), static_cast<int>(val.size()),
                             SQLITE_TRANSIENT) == SQLITE_OK;
}

static inline bool bind_int(sqlite3_stmt* stmt, int idx, int val) {
    return sqlite3_bind_int(stmt, idx, val) == SQLITE_OK;
}

static inline bool bind_int64(sqlite3_stmt* stmt, int idx, int64_t val) {
    return sqlite3_bind_int64(stmt, idx, val) == SQLITE_OK;
}

static inline bool bind_double(sqlite3_stmt* stmt, int idx, double val) {
    return sqlite3_bind_double(stmt, idx, val) == SQLITE_OK;
}

// ============================================================
// Enum ↔ string conversions
// ============================================================

/// Strict RFC 3629 UTF-8 validation + RFC 8259 JSON string escaping matching nlohmann::json::dump().
/// Returns false on any ill-formed UTF-8 byte sequence (lone continuation, overlong, surrogate,
/// >U+10FFFF, or truncated sequence) so invalid JSON can never be written to the database.
static bool append_json_string(std::string& out, std::string_view s) {
    out.push_back('"');
    const char* data = s.data();
    const std::size_t n = s.size();
    std::size_t chunk_start = 0;
    for (std::size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c < 0x80) {
            if (c >= 0x20 && c != '"' && c != '\\') {
                ++i;
                continue;
            }
            if (i > chunk_start) {
                out.append(data + chunk_start, i - chunk_start);
            }
            switch (c) {
                case '"':  out.append("\\\"", 2); break;
                case '\\': out.append("\\\\", 2); break;
                case '\b': out.append("\\b", 2); break;
                case '\f': out.append("\\f", 2); break;
                case '\n': out.append("\\n", 2); break;
                case '\r': out.append("\\r", 2); break;
                case '\t': out.append("\\t", 2); break;
                default: {
                    static constexpr char hex[] = "0123456789abcdef";
                    char esc[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 0x0f]};
                    out.append(esc, 6);
                    break;
                }
            }
            ++i;
            chunk_start = i;
            continue;
        }
        // Multi-byte UTF-8 strict RFC 3629 check
        auto is_cont = [](unsigned char b) noexcept { return (b & 0xC0u) == 0x80u; };
        if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n || !is_cont(static_cast<unsigned char>(data[i + 1])))
                return false;
            i += 2;
        } else if (c == 0xE0) {
            if (i + 2 >= n) return false;
            const unsigned char b1 = static_cast<unsigned char>(data[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(data[i + 2]);
            if (b1 < 0xA0 || b1 > 0xBF || !is_cont(b2)) return false;
            i += 3;
        } else if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
            if (i + 2 >= n || !is_cont(static_cast<unsigned char>(data[i + 1])) ||
                !is_cont(static_cast<unsigned char>(data[i + 2])))
                return false;
            i += 3;
        } else if (c == 0xED) {
            if (i + 2 >= n) return false;
            const unsigned char b1 = static_cast<unsigned char>(data[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(data[i + 2]);
            if (b1 < 0x80 || b1 > 0x9F || !is_cont(b2)) return false;  // reject UTF-16 surrogates
            i += 3;
        } else if (c == 0xF0) {
            if (i + 3 >= n) return false;
            const unsigned char b1 = static_cast<unsigned char>(data[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(data[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(data[i + 3]);
            if (b1 < 0x90 || b1 > 0xBF || !is_cont(b2) || !is_cont(b3)) return false;
            i += 4;
        } else if (c >= 0xF1 && c <= 0xF3) {
            if (i + 3 >= n || !is_cont(static_cast<unsigned char>(data[i + 1])) ||
                !is_cont(static_cast<unsigned char>(data[i + 2])) ||
                !is_cont(static_cast<unsigned char>(data[i + 3])))
                return false;
            i += 4;
        } else if (c == 0xF4) {
            if (i + 3 >= n) return false;
            const unsigned char b1 = static_cast<unsigned char>(data[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(data[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(data[i + 3]);
            if (b1 < 0x80 || b1 > 0x8F || !is_cont(b2) || !is_cont(b3)) return false;
            i += 4;
        } else {
            return false;  // lone continuation (0x80..0xBF), overlong 0xC0/0xC1, or >0xF4
        }
    }
    if (n > chunk_start) {
        out.append(data + chunk_start, n - chunk_start);
    }
    out.push_back('"');
    return true;
}

/// Reuse nlohmann::json(v).dump() directly so coordinate formatting is 100% byte-for-byte
/// identical to the locked nlohmann::json 3.12.0 representation (including 0.0001, -0.0, NaN/Inf).
static void append_json_double(std::string& out, double v) {
    out.append(nlohmann::json(v).dump());
}

/// Serialize sorted key→string entries directly to JSON without intermediate DOM trees.
static util::Result<std::string> serialize_sorted_kv_json(
    std::vector<std::pair<std::string_view, std::string_view>>& entries)
{
    if (entries.empty()) return std::string("{}");
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::size_t approx = 2 + entries.size() * 6;
    for (const auto& [k, v] : entries) approx += k.size() + v.size();
    std::string out;
    out.reserve(approx);
    out.push_back('{');
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) out.push_back(',');
        if (!append_json_string(out, entries[i].first)) {
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Invalid UTF-8 in property key"));
        }
        out.push_back(':');
        if (!append_json_string(out, entries[i].second)) {
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Invalid UTF-8 in property value"));
        }
    }
    out.push_back('}');
    return out;
}

/// Serialize a string→string properties map to JSON.
static util::Result<std::string> properties_to_json(
    const std::unordered_map<std::string, std::string>& props)
{
    if (props.empty()) return std::string("{}");
    std::vector<std::pair<std::string_view, std::string_view>> entries;
    entries.reserve(props.size());
    for (const auto& [key, value] : props) {
        entries.emplace_back(key, value);
    }
    return serialize_sorted_kv_json(entries);
}

/// Serialize a symbol's properties + pin definitions to the properties_json column.
/// insert 与 update 共用同一份序列化：只有一处写 _pins_json，更新之后回读的
/// pins() 才不会凭空变空（update 曾只写 properties，pin 定义被丢在库里）。
/// pins() 为空时显式清掉 _pins_json：免得不存在的引脚从旧 JSON 里复活。
static util::Result<std::string> symbol_properties_json(const core::Symbol& sym)
{
    const auto& raw_props = sym.properties();
    const auto& pins = sym.pins();

    std::string pins_str;
    if (!pins.empty()) {
        pins_str.reserve(pins.size() * 96 + 2);
        pins_str.push_back('[');
        for (std::size_t i = 0; i < pins.size(); ++i) {
            if (i > 0) pins_str.push_back(',');
            const auto& p = pins[i];
            pins_str.append("{\"electrical_type\":");
            if (!append_json_string(pins_str, p.electrical_type)) {
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Invalid UTF-8 in pin electrical_type"));
            }
            pins_str.append(",\"name\":");
            if (!append_json_string(pins_str, p.name)) {
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Invalid UTF-8 in pin name"));
            }
            pins_str.append(",\"number\":");
            if (!append_json_string(pins_str, p.number)) {
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Invalid UTF-8 in pin number"));
            }
            pins_str.append(",\"x\":");
            append_json_double(pins_str, p.x);
            pins_str.append(",\"y\":");
            append_json_double(pins_str, p.y);
            pins_str.push_back('}');
        }
        pins_str.push_back(']');
    }

    std::vector<std::pair<std::string_view, std::string_view>> entries;
    entries.reserve(raw_props.size() + (pins.empty() ? 0 : 1));
    for (const auto& [key, value] : raw_props) {
        if (key == "_pins_json") continue;
        entries.emplace_back(key, value);
    }
    if (!pins.empty()) {
        entries.emplace_back("_pins_json", pins_str);
    }
    return serialize_sorted_kv_json(entries);
}

/// Deserialize JSON back into a properties map.
static std::unordered_map<std::string, std::string>
json_to_properties(const std::string& json,
                   std::initializer_list<std::string_view> keys = {})
{
    std::unordered_map<std::string, std::string> props;
    if (json.empty()) return props;
    try {
        auto j = nlohmann::json::parse(json);
        if (j.is_object()) {
            for (auto& [key, value] : j.items()) {
                if (keys.size() && std::find(keys.begin(), keys.end(), key) == keys.end()) continue;
                props[key] = value.is_string() ? value.get<std::string>()
                                               : value.dump();
            }
        }
    } catch (const nlohmann::json::exception&) {
        // Corrupt JSON — leave properties empty
    }
    return props;
}

// ============================================================
// LibraryRepository
// ============================================================

util::Result<core::LibraryMeta> LibraryRepository::insert(const core::LibraryMeta& lib) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    // 身份是来源路径，不是名字：同名不同来源的库必须落在不同行上。
    // 未落盘的虚拟库来源键为空，此时身份就是 UUID，不做去重。
    core::LibraryMeta l = lib;
    if (l.source_key.empty())
        l.source_key = existing_source_key(l.file_path);
    if (!l.source_key.empty()) {
        if (auto existing = find_by_source_key(l.source_key)) {
            if (auto committed = tx.finish(); !committed)
                return std::unexpected(committed.error());
            return *existing;  // 同一来源已在册 —— 保留原 UUID
        }
    }

    const char* sql =
        "INSERT INTO libraries(id,name,file_path,component_library_id,description,source_key) "
        "VALUES(?1,?2,?3,?4,?5,?6)";
    if (l.id.empty()) l.id = make_uuid();
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) return std::unexpected(util::Error::make<Kind::DbError>(sqlite3_errmsg(db_)));
    bind_text(stmt, 1, l.id); bind_text(stmt, 2, l.name);
    bind_text(stmt, 3, path_to_utf8(l.file_path)); bind_text_nullable(stmt, 4, l.component_library_id);
    bind_text(stmt, 5, l.description);
    bind_text_nullable(stmt, 6, l.source_key);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) return std::unexpected(util::Error::make<Kind::DbError>(sqlite3_errmsg(db_)));
    if (auto committed = tx.finish(); !committed)
        return std::unexpected(committed.error());
    return l;
}

util::Result<core::LibraryMeta> LibraryRepository::find_by_source_key(const std::string& key) {
    if (key.empty()) {
        return std::unexpected(util::Error::make<Kind::NotFound>("Library has no source key"));
    }
    const char* sql =
        "SELECT id,name,file_path,component_library_id,description,source_key FROM libraries "
        "WHERE source_key = ?1";
    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr) != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find library by source key prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        core::LibraryMeta m;
        m.id = col_text(stmt, 0); m.name = col_text(stmt, 1);
        m.file_path = path_from_utf8(col_text(stmt, 2)); m.component_library_id = col_text(stmt, 3);
        m.description = col_text(stmt, 4); m.source_key = col_text(stmt, 5);
        return m;
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find library by source key step: " + std::string(sqlite3_errmsg(db_))));
    }
    return std::unexpected(util::Error::make<Kind::NotFound>("Library not found: " + key));
}

util::Result<core::LibraryMeta> LibraryRepository::upsert_by_source_key(
    const core::LibraryMeta& lib) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    core::LibraryMeta incoming = lib;
    if (incoming.source_key.empty())
        incoming.source_key = existing_source_key(incoming.file_path);
    if (incoming.source_key.empty()) {
        auto res = insert(incoming);  // 虚拟库：按 UUID 落行
        if (!res) return res;
        if (auto committed = tx.finish(); !committed)
            return std::unexpected(committed.error());
        return res;
    }

    auto existing = find_by_source_key(incoming.source_key);
    if (!existing) {
        if (existing.error().kind() != Kind::NotFound)
            return std::unexpected(existing.error());
        auto res = insert(incoming);
        if (!res) return res;
        if (auto committed = tx.finish(); !committed)
            return std::unexpected(committed.error());
        return res;
    }

    // 同一源文件被配置到两个不同组件库：报归属冲突，不暗中改 owner
    if (!existing->component_library_id.empty() && !incoming.component_library_id.empty() &&
        existing->component_library_id != incoming.component_library_id)
    {
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Source belongs to component library " + existing->component_library_id +
            ", cannot reassign to " + incoming.component_library_id + ": " +
            incoming.source_key));
    }

    // 命中同一来源：保留 UUID，刷新显示名、路径与归属
    core::LibraryMeta updated = *existing;
    updated.name = incoming.name;
    updated.file_path = incoming.file_path;
    updated.description = incoming.description;
    if (!incoming.component_library_id.empty())
        updated.component_library_id = incoming.component_library_id;

    const char* sql =
        "UPDATE libraries SET name=?1, file_path=?2, component_library_id=?3, description=?4, "
        "updated_at=datetime('now') WHERE id=?5";
    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr) != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Upsert library prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    bind_text(stmt, 1, updated.name);
    bind_text(stmt, 2, path_to_utf8(updated.file_path));
    bind_text_nullable(stmt, 3, updated.component_library_id);
    bind_text(stmt, 4, updated.description);
    bind_text(stmt, 5, updated.id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Upsert library step: " + std::string(sqlite3_errmsg(db_))));
    }
    if (auto committed = tx.finish(); !committed)
        return std::unexpected(committed.error());
    return updated;
}

util::Result<std::vector<core::LibraryMeta>> LibraryRepository::find_all() {
    const char* sql = "SELECT id,name,file_path,component_library_id,description,source_key "
                      "FROM libraries ORDER BY name";
    std::vector<core::LibraryMeta> result;
    ScopedStmt stmt;
    // 读不出来必须报错：把查询失败当「一行都没有」会让按归属/锁做的写入判定
    // 以为目标库没登记过，直接放行
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all libraries prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        core::LibraryMeta m;
        m.id = col_text(stmt, 0); m.name = col_text(stmt, 1);
        m.file_path = path_from_utf8(col_text(stmt, 2)); m.component_library_id = col_text(stmt, 3);
        m.description = col_text(stmt, 4); m.source_key = col_text(stmt, 5);
        result.push_back(m);
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all libraries step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

int LibraryRepository::count() const {
    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM libraries", -1, stmt.ref(), nullptr) == SQLITE_OK
        && sqlite3_step(stmt) == SQLITE_ROW) return sqlite3_column_int(stmt, 0);
    return 0;
}

util::Result<void> LibraryRepository::remove(const core::Uuid& id) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, "DELETE FROM libraries WHERE id = ?", -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) return std::unexpected(util::Error::make<Kind::DbError>(sqlite3_errmsg(db_)));
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) != SQLITE_DONE)
        return std::unexpected(util::Error::make<Kind::DbError>(sqlite3_errmsg(db_)));
    return tx.finish();
}

// ============================================================
// SymbolRepository
// ============================================================

core::Symbol SymbolRepository::row_to_symbol(sqlite3_stmt* stmt) const {
    core::Symbol sym;
    // Column order matches the SELECT list in all queries:
    // 0:id  1:library_id  2:name  3:lib_id  4:default_value
    // 5:footprint_ref  6:datasheet  7:description  8:mpn
    // 9:reference_prefix  10:is_power  11:pin_count
    // 12:component_type  13:package_type  14:properties_json
    // 15:Kicad_Forge_ID  16:Pre_Kicad_Forge_ID
    sym.set_id(col_text(stmt, 0));
    sym.set_library_id(col_text(stmt, 1));
    sym.set_name(col_text(stmt, 2));
    sym.set_lib_id(col_text(stmt, 3));
    sym.set_default_value(col_text(stmt, 4));
    sym.set_footprint(col_text(stmt, 5));
    sym.set_datasheet(col_text(stmt, 6));
    sym.set_description(col_text(stmt, 7));
    sym.set_mpn(col_text(stmt, 8));
    sym.set_reference_prefix(col_text(stmt, 9));
    sym.set_power(col_int(stmt, 10) != 0);
    int db_pin_count = col_int(stmt, 11);
    sym.component_type_id = col_text(stmt, 12);
    sym.package_type_id   = col_text(stmt, 13);
    auto props = json_to_properties(col_text(stmt, 14));
    // Restore pin definitions from properties JSON
    auto pins_json = props.find("_pins_json");
    if (pins_json != props.end()) {
        try {
            auto j = nlohmann::json::parse(pins_json->second);
            if (j.is_array()) {
                for (auto& pj : j) {
                    core::PinDefinition pin;
                    pin.name = pj.value("name", "");
                    pin.number = pj.value("number", "");
                    pin.electrical_type = pj.value("electrical_type", "");
                    pin.x = pj.value("x", 0.0);
                    pin.y = pj.value("y", 0.0);
                    sym.add_pin(std::move(pin));
                }
            }
        } catch (...) {}
        props.erase(pins_json);
    }
    for (auto& [k, v] : props) sym.set_property(k, v);
    sym.set_Kicad_Forge_ID(col_text(stmt, 15));
    sym.set_Pre_Kicad_Forge_ID(col_text(stmt, 16));
    // Preserve pin_count from DB even if pins_ deserialization failed
    if (sym.pin_count() == 0 && db_pin_count > 0) {
        sym.set_property("_pin_count", std::to_string(db_pin_count));
    }
    return sym;
}

bool SymbolRepository::bind_symbol_params(sqlite3_stmt* stmt,
                                          const core::Symbol& sym,
                                          const std::string& properties_json) const {
    // Params: id(1), library_id(2), name(3), lib_id(4), default_value(5),
    // footprint_ref(6), datasheet(7), description(8), mpn(9),
    // reference_prefix(10), is_power(11), pin_count(12),
    // component_type(13), package_type(14), properties_json(15),
    // Kicad_Forge_ID(16), Pre_Kicad_Forge_ID(17)
    return bind_text(stmt, 1,  sym.id()) &&
           bind_text(stmt, 2,  sym.library_id()) &&
           bind_text(stmt, 3,  sym.name()) &&
           bind_text(stmt, 4,  sym.lib_id()) &&
           bind_text(stmt, 5,  sym.default_value()) &&
           bind_text(stmt, 6,  sym.footprint()) &&
           bind_text(stmt, 7,  sym.datasheet()) &&
           bind_text(stmt, 8,  sym.description()) &&
           bind_text(stmt, 9,  sym.mpn()) &&
           bind_text(stmt, 10, sym.reference_prefix()) &&
           bind_int(stmt, 11, sym.is_power() ? 1 : 0) &&
           bind_int(stmt, 12, sym.pin_count()) &&
           bind_text(stmt, 13, sym.component_type_id) &&
           bind_text(stmt, 14, sym.package_type_id) &&
           bind_text(stmt, 15, properties_json) &&
           bind_text(stmt, 16, sym.Kicad_Forge_ID()) &&
           bind_text(stmt, 17, sym.Pre_Kicad_Forge_ID());
}

util::Result<core::Symbol> SymbolRepository::insert(const core::Symbol& sym) {
    auto props_json = symbol_properties_json(sym);
    if (!props_json)
        return std::unexpected(props_json.error());

    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    // Ensure default library exists for foreign key
    if (sym.library_id() == "default" &&
        sqlite3_exec(db_, "INSERT OR IGNORE INTO libraries(id,name,file_path,component_library_id) "
                         "VALUES('default','Default Library','',NULL)",
                     nullptr, nullptr, nullptr) != SQLITE_OK)
        return std::unexpected(make_repo_sqlite_error(db_, "Ensure default library"));
    static constexpr const char* kSql =
        "INSERT OR IGNORE INTO symbols (id, library_id, name, lib_id, default_value, "
        "footprint_ref, datasheet, description, mpn, reference_prefix, "
        "is_power, pin_count, component_type, package_type, properties_json, "
        "Kicad_Forge_ID, Pre_Kicad_Forge_ID) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, "
        "?13, ?14, ?15, ?16, ?17)";

    core::Symbol s = sym;
    if (s.id().empty()) s.set_id(make_uuid());
    if (s.Kicad_Forge_ID().empty()) s.set_Kicad_Forge_ID(core::Symbol::compute_hash(s));

    {
        StmtLease stmt(db_, session_, insert_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert symbol prepare"));
        if (!bind_symbol_params(stmt, s, *props_json))
            return std::unexpected(make_repo_sqlite_error(db_, "Insert symbol bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert symbol step"));
        if (sqlite3_changes(db_) != 1) {
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Insert symbol ignored (duplicate key or constraint): " + s.name()));
        }
    }
    if (auto committed = tx.finish(); !committed)
        return std::unexpected(committed.error());
    return s;
}

util::Result<void> SymbolRepository::update(const core::Symbol& sym) {
    auto props_json = symbol_properties_json(sym);
    if (!props_json)
        return std::unexpected(props_json.error());

    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "UPDATE symbols SET name=?1, default_value=?2, footprint_ref=?3, "
        "datasheet=?4, description=?5, mpn=?6, reference_prefix=?7, "
        "is_power=?8, pin_count=?9, component_type=?10, package_type=?11, "
        "properties_json=?12, Kicad_Forge_ID=?13, Pre_Kicad_Forge_ID=?14 "
        "WHERE id=?15";

    {
        StmtLease stmt(db_, session_, update_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Update symbol prepare"));
        const bool bound =
            bind_text(stmt, 1,  sym.name()) &&
            bind_text(stmt, 2,  sym.default_value()) &&
            bind_text(stmt, 3,  sym.footprint()) &&
            bind_text(stmt, 4,  sym.datasheet()) &&
            bind_text(stmt, 5,  sym.description()) &&
            bind_text(stmt, 6,  sym.mpn()) &&
            bind_text(stmt, 7,  sym.reference_prefix()) &&
            bind_int(stmt, 8,  sym.is_power() ? 1 : 0) &&
            bind_int(stmt, 9,  sym.pin_count()) &&
            bind_text(stmt, 10, sym.component_type_id) &&
            bind_text(stmt, 11, sym.package_type_id) &&
            bind_text(stmt, 12, *props_json) &&
            bind_text(stmt, 13, sym.Kicad_Forge_ID()) &&
            bind_text(stmt, 14, sym.Pre_Kicad_Forge_ID()) &&
            bind_text(stmt, 15, sym.id());
        if (!bound)
            return std::unexpected(make_repo_sqlite_error(db_, "Update symbol bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Update symbol step"));
        if (sqlite3_changes(db_) != 1) {
            return std::unexpected(util::Error::make<Kind::NotFound>(
                "Symbol not found for update: " + sym.id()));
        }
    }
    return tx.finish();
}

util::Result<bool> SymbolRepository::update_component_type_if_current(
    const core::Uuid& id, const std::string& expected_type_id,
    const std::string& new_type_id) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    // COALESCE 把 NULL 和空串当成同一件事（老行的 component_type 可能是 NULL）；
    // 值与目标相同不算变更，不让「没改」被计成 updated
    const char* sql =
        "UPDATE symbols SET component_type = ?3 "
        "WHERE id = ?1 AND COALESCE(component_type, '') = ?2 "
        "AND COALESCE(component_type, '') <> ?3";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Update symbol type prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);
    bind_text(stmt, 2, expected_type_id);
    bind_text(stmt, 3, new_type_id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Update symbol type step: " + std::string(sqlite3_errmsg(db_))));
    }
    const bool updated = sqlite3_changes(db_) > 0;
    if (auto committed = tx.finish(); !committed)
        return std::unexpected(committed.error());
    return updated;
}

util::Result<void> SymbolRepository::remove(const core::Uuid& id) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    const char* sql = "DELETE FROM symbols WHERE id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete symbol prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete symbol step: " + std::string(sqlite3_errmsg(db_))));
    }
    return tx.finish();
}

util::Result<core::Symbol> SymbolRepository::find_by_name(const std::string& name) {
    const char* sql =
        "SELECT id, library_id, name, lib_id, default_value, footprint_ref, "
        "datasheet, description, mpn, reference_prefix, is_power, pin_count, "
        "component_type, package_type, properties_json, Kicad_Forge_ID, Pre_Kicad_Forge_ID "
        "FROM symbols WHERE name = ?1 LIMIT 1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol by name prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, name);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return row_to_symbol(stmt);
    }
    if (rc == SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::NotFound>("Symbol not found: " + name));
    }
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Find symbol by name step: " + std::string(sqlite3_errmsg(db_))));
}

util::Result<core::Symbol> SymbolRepository::find_by_id(const core::Uuid& id) {
    const char* sql =
        "SELECT id, library_id, name, lib_id, default_value, footprint_ref, "
        "datasheet, description, mpn, reference_prefix, is_power, pin_count, "
        "component_type, package_type, properties_json, Kicad_Forge_ID, Pre_Kicad_Forge_ID "
        "FROM symbols WHERE id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol by id prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return row_to_symbol(stmt);
    }
    if (rc == SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::NotFound>("Symbol not found: " + id));
    }
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Find symbol by id step: " + std::string(sqlite3_errmsg(db_))));
}

util::Result<std::unordered_map<std::string, SymbolRepository::ImportIdentity>>
SymbolRepository::import_identities_by_name(const core::Uuid& library_id) {
    ScopedStmt stmt;
    constexpr auto sql = "SELECT name,id,component_type,package_type,Kicad_Forge_ID,Pre_Kicad_Forge_ID "
                         "FROM symbols WHERE library_id=?1";
    if (sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr) != SQLITE_OK)
        return std::unexpected(util::Error::make<Kind::DbError>(sqlite3_errmsg(db_)));
    bind_text(stmt, 1, library_id);
    std::unordered_map<std::string, ImportIdentity> identities;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
        identities.emplace(col_text(stmt, 0), ImportIdentity{col_text(stmt, 1), col_text(stmt, 2),
                           col_text(stmt, 3), col_text(stmt, 4), col_text(stmt, 5)});
    if (rc != SQLITE_DONE)
        return std::unexpected(util::Error::make<Kind::DbError>(sqlite3_errmsg(db_)));
    return identities;
}

util::Result<std::vector<core::Symbol>> SymbolRepository::find_by_library(
    const core::Uuid& lib_id) {
    const char* sql =
        "SELECT id, library_id, name, lib_id, default_value, footprint_ref, "
        "datasheet, description, mpn, reference_prefix, is_power, pin_count, "
        "component_type, package_type, properties_json, Kicad_Forge_ID, Pre_Kicad_Forge_ID "
        "FROM symbols WHERE library_id = ?1 ORDER BY name";

    std::vector<core::Symbol> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols by library prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, lib_id);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_symbol(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols by library step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

namespace
{
/// COUNT(*) 引用查询：查询本身失败必须报错 —— 返回 0 会被当成"没人引用"，
/// 于是删类型时静默放行。
util::Result<int> count_rows_by_type(sqlite3* db, const char* sql, const std::string& type_id,
                                     const char* what)
{
    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db, sql, -1, stmt.ref(), nullptr) != SQLITE_OK)
    {
        return std::unexpected(util::Error::make<Kind::DbError>(
            std::string(what) + " prepare: " + std::string(sqlite3_errmsg(db))));
    }
    bind_text(stmt, 1, type_id);
    if (sqlite3_step(stmt) != SQLITE_ROW)
    {
        return std::unexpected(util::Error::make<Kind::DbError>(
            std::string(what) + " step: " + std::string(sqlite3_errmsg(db))));
    }
    return sqlite3_column_int(stmt, 0);
}
}  // namespace

util::Result<int> SymbolRepository::count_by_component_type(const std::string& type_id) const {
    return count_rows_by_type(db_, "SELECT COUNT(*) FROM symbols WHERE component_type = ?1",
                              type_id, "Count symbols by component type");
}

util::Result<std::vector<core::Symbol>> SymbolRepository::find_all() {
    const char* sql =
        "SELECT id, library_id, name, lib_id, default_value, footprint_ref, "
        "datasheet, description, mpn, reference_prefix, is_power, pin_count, "
        "component_type, package_type, properties_json, Kicad_Forge_ID, Pre_Kicad_Forge_ID "
        "FROM symbols ORDER BY name";

    std::vector<core::Symbol> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all symbols prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_symbol(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all symbols step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Symbol>> SymbolRepository::find_summaries(
    const std::string& keyword, const core::Uuid& library_id) {
    // 列顺序固定：0:id 1:library_id 2:name 3:default_value 4:footprint_ref
    // 5:pin_count 6:mpn 7:component_type 8:is_power 9:reference_prefix 10:_on_board
    std::string sql =
        "SELECT id, library_id, name, default_value, footprint_ref, pin_count, mpn, "
        "component_type, is_power, reference_prefix, "
        "CASE WHEN is_power = 0 AND COALESCE(footprint_ref, '') = '' "
        "AND INSTR(COALESCE(properties_json, ''), '_on_board') > 0 "
        "AND json_valid(properties_json) "
        "THEN COALESCE(json_extract(properties_json, '$._on_board'), '') ELSE '' END "
        "FROM symbols";
    const bool has_keyword = !keyword.empty();
    if (has_keyword) {
        sql += library_id.empty() ? " WHERE " : " WHERE library_id = ?4 AND ";
        sql += "(name LIKE ?1 OR description LIKE ?2 OR mpn LIKE ?3)";
    } else if (!library_id.empty()) {
        sql += " WHERE library_id = ?1";
    }
    sql += " ORDER BY name";

    std::vector<core::Symbol> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol summaries prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    if (has_keyword) {
        std::string pattern = "%" + keyword + "%";
        bind_text(stmt, 1, pattern);
        bind_text(stmt, 2, pattern);
        bind_text(stmt, 3, pattern);
        if (!library_id.empty()) bind_text(stmt, 4, library_id);
    } else if (!library_id.empty()) {
        bind_text(stmt, 1, library_id);
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        core::Symbol sym;
        sym.set_id(col_text(stmt, 0));
        sym.set_library_id(col_text(stmt, 1));
        sym.set_name(col_text(stmt, 2));
        sym.set_default_value(col_text(stmt, 3));
        sym.set_footprint(col_text(stmt, 4));
        const int pins = col_int(stmt, 5);
        if (pins > 0) sym.set_property("_pin_count", std::to_string(pins));
        sym.set_mpn(col_text(stmt, 6));
        sym.component_type_id = col_text(stmt, 7);
        sym.set_power(col_int(stmt, 8) != 0);
        sym.set_reference_prefix(col_text(stmt, 9));
        auto on_board = col_text(stmt, 10);
        if (!on_board.empty()) sym.set_property("_on_board", std::move(on_board));
        result.push_back(std::move(sym));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol summaries step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

namespace {

util::Error symbol_query_error(sqlite3* db) {
    return util::Error::make<Kind::DbError>("Query symbol summaries: " + std::string(sqlite3_errmsg(db)));
}

constexpr auto kUnclassified = "COALESCE(s.component_type, '') IN ('', 'Unknown')";

util::Result<ScopedStmt> prepare_symbol_query(sqlite3* db, const SymbolQueryFilter& filter,
                                              std::string_view projection, std::string_view suffix = {},
                                              bool include_lock = false) {
    const bool filter_unclassified =
        filter.type_id == core::builtin_component_id(core::ComponentType::Unknown);
    std::string sql = "SELECT ";
    sql += projection;
    sql += " FROM symbols s";
    if (include_lock)
        sql += " LEFT JOIN libraries l ON l.id = s.library_id"
               " LEFT JOIN component_libraries c ON c.id = l.component_library_id";
    sql += " WHERE 1=1";
    if (!filter.keyword.empty())
        sql += " AND (s.name LIKE :keyword OR s.description LIKE :keyword OR s.mpn LIKE :keyword)";
    if (!filter.library_id.empty())
        sql += " AND s.library_id = :library";
    if (!filter.component_library_id.empty())
        sql += " AND s.library_id IN (SELECT id FROM libraries WHERE component_library_id = :component)";
    if (filter_unclassified)
        sql += std::string(" AND ") + kUnclassified;
    else if (!filter.type_id.empty())
        sql += " AND s.component_type = :type";
    sql += suffix;
    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, stmt.ref(), nullptr) != SQLITE_OK)
        return std::unexpected(symbol_query_error(db));
    const auto bind_filter = [&](const char* parameter, const std::string& value) {
        if (!value.empty())
            bind_text(stmt, sqlite3_bind_parameter_index(stmt, parameter), value);
    };
    bind_filter(":keyword", filter.keyword.empty() ? "" : "%" + filter.keyword + "%");
    bind_filter(":library", filter.library_id);
    bind_filter(":component", filter.component_library_id);
    if (!filter_unclassified)
        bind_filter(":type", filter.type_id);
    return stmt;
}

constexpr auto kClassificationColumns =
    "s.id, s.library_id, s.name, s.default_value, s.mpn, s.description, "
    "s.component_type, s.properties_json, COALESCE(l.component_library_id, '')";

ClassificationRow read_classification_row(sqlite3_stmt* stmt)
{
    ClassificationRow row;
    auto& symbol = row.symbol;
    symbol.set_id(col_text(stmt, 0));
    symbol.set_library_id(col_text(stmt, 1));
    symbol.set_name(col_text(stmt, 2));
    symbol.set_default_value(col_text(stmt, 3));
    symbol.set_mpn(col_text(stmt, 4));
    symbol.set_description(col_text(stmt, 5));
    symbol.component_type_id = col_text(stmt, 6);
    for (const auto& [key, value] : json_to_properties(col_text(stmt, 7), {"reference", "keywords"}))
        symbol.set_property(key, value);
    row.component_library_id = col_text(stmt, 8);
    return row;
}

void bind_page(sqlite3_stmt* stmt, int64_t offset, int64_t limit) {
    sqlite3_bind_int64(stmt, sqlite3_bind_parameter_index(stmt, ":limit"), limit);
    sqlite3_bind_int64(stmt, sqlite3_bind_parameter_index(stmt, ":offset"), offset);
}

util::Result<std::vector<core::Uuid>> read_symbol_ids(sqlite3* db, sqlite3_stmt* stmt) {
    std::vector<core::Uuid> ids;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
        ids.push_back(col_text(stmt, 0));
    if (rc != SQLITE_DONE)
        return std::unexpected(symbol_query_error(db));
    return ids;
}

}  // namespace

bool SymbolScope::contains(const std::string& package, const std::string& library) const
{
    return (component_library_id.empty() || component_library_id == package)
        && (library_id.empty() || library_id == library);
}

namespace
{
util::Result<void> validate_symbol_scope_on_handle(sqlite3* db, const SymbolScope& scope)
{
    if (!scope.component_library_id.empty())
    {
        ScopedStmt stmt;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM component_libraries WHERE id = ?1",
                               -1, stmt.ref(), nullptr) != SQLITE_OK)
            return std::unexpected(symbol_query_error(db));
        if (sqlite3_bind_text(stmt, 1, scope.component_library_id.c_str(),
                              static_cast<int>(scope.component_library_id.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            return std::unexpected(symbol_query_error(db));
        const auto rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE)
            return std::unexpected(
                util::Error::make<Kind::ValidationError>("Unknown component_library_id"));
        if (rc != SQLITE_ROW)
            return std::unexpected(symbol_query_error(db));
    }
    if (!scope.library_id.empty())
    {
        ScopedStmt stmt;
        if (sqlite3_prepare_v2(db, "SELECT component_library_id FROM libraries WHERE id = ?1",
                               -1, stmt.ref(), nullptr) != SQLITE_OK)
            return std::unexpected(symbol_query_error(db));
        if (sqlite3_bind_text(stmt, 1, scope.library_id.c_str(),
                              static_cast<int>(scope.library_id.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            return std::unexpected(symbol_query_error(db));
        const auto rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE)
            return std::unexpected(util::Error::make<Kind::ValidationError>("Unknown library_id"));
        if (rc != SQLITE_ROW)
            return std::unexpected(symbol_query_error(db));
        if (!scope.contains(col_text(stmt, 0), scope.library_id))
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "library_id does not belong to component_library_id"));
    }
    return {};
}
}  // namespace

util::Result<void> SymbolScope::validate(const DbSession& session) const
{
    return validate_symbol_scope_on_handle(session.handle(), *this);
}

util::Result<void> SymbolScope::validate(const ReadSnapshot& snapshot) const
{
    return validate_symbol_scope_on_handle(snapshot.handle(), *this);
}

util::Result<ClassificationCounts> SymbolRepository::classification_counts(const SymbolScope& scope)
{
    const SymbolQueryFilter filter{.library_id = scope.library_id,
                                   .component_library_id = scope.component_library_id};
    auto stmt = prepare_symbol_query(db_, filter,
        std::string("COUNT(*), COUNT(CASE WHEN NOT (") + kUnclassified + ") THEN 1 END)");
    if (!stmt) return std::unexpected(stmt.error());
    if (sqlite3_step(*stmt) != SQLITE_ROW) return std::unexpected(symbol_query_error(db_));
    return ClassificationCounts{col_int(*stmt, 0), col_int(*stmt, 1)};
}

util::Result<std::vector<ClassificationRow>> SymbolRepository::classification_rows(
    const SymbolScope& scope, bool unclassified_only, std::size_t limit,
    const std::optional<std::pair<std::string, std::string>>& after)
{
    const SymbolQueryFilter filter{.library_id = scope.library_id,
                                   .component_library_id = scope.component_library_id};
    std::string suffix;
    if (unclassified_only) suffix = std::string(" AND ") + kUnclassified;
    if (after) suffix += " AND (s.name, s.id) > (:name, :id)";
    suffix += " ORDER BY s.name, s.id LIMIT :limit";
    auto stmt = prepare_symbol_query(db_, filter, kClassificationColumns, suffix, true);
    if (!stmt) return std::unexpected(stmt.error());
    if (after)
    {
        bind_text(*stmt, sqlite3_bind_parameter_index(*stmt, ":name"), after->first);
        bind_text(*stmt, sqlite3_bind_parameter_index(*stmt, ":id"), after->second);
    }
    sqlite3_bind_int64(*stmt, sqlite3_bind_parameter_index(*stmt, ":limit"), static_cast<int64_t>(limit));
    std::vector<ClassificationRow> rows;
    int rc;
    while ((rc = sqlite3_step(*stmt)) == SQLITE_ROW)
        rows.push_back(read_classification_row(*stmt));
    if (rc != SQLITE_DONE) return std::unexpected(symbol_query_error(db_));
    return rows;
}

util::Result<ClassificationRow> SymbolRepository::classification_row(const core::Uuid& id)
{
    auto stmt = prepare_symbol_query(db_, {}, kClassificationColumns, " AND s.id = :id", true);
    if (!stmt) return std::unexpected(stmt.error());
    bind_text(*stmt, sqlite3_bind_parameter_index(*stmt, ":id"), id);
    const auto rc = sqlite3_step(*stmt);
    if (rc == SQLITE_ROW) return read_classification_row(*stmt);
    if (rc == SQLITE_DONE)
        return std::unexpected(util::Error::make<Kind::NotFound>("Symbol not found: " + id));
    return std::unexpected(symbol_query_error(db_));
}

util::Result<int64_t> SymbolRepository::count_summaries(const SymbolQueryFilter& filter) const {
    auto stmt = prepare_symbol_query(db_, filter, "COUNT(*)");
    if (!stmt)
        return std::unexpected(stmt.error());
    if (sqlite3_step(*stmt) != SQLITE_ROW)
        return std::unexpected(symbol_query_error(db_));
    return sqlite3_column_int64(*stmt, 0);
}

util::Result<std::vector<DuplicateSymbolRow>> SymbolRepository::duplicate_scan_rows(
    const SymbolScope& scope, const std::string& after_id, std::size_t limit)
{
    const SymbolQueryFilter filter{.library_id = scope.library_id,
                                   .component_library_id = scope.component_library_id};
    auto stmt = prepare_symbol_query(db_, filter,
        "s.id, s.name, s.library_id, l.name, l.component_library_id, c.name, "
        "l.file_path, s.mpn, s.footprint_ref, s.pin_count, s.properties_json",
        " AND s.id > :after ORDER BY s.id LIMIT :limit", true);
    if (!stmt) return std::unexpected(stmt.error());
    bind_text(*stmt, sqlite3_bind_parameter_index(*stmt, ":after"), after_id);
    sqlite3_bind_int64(*stmt, sqlite3_bind_parameter_index(*stmt, ":limit"),
                       static_cast<int64_t>(limit));
    std::vector<DuplicateSymbolRow> rows;
    int rc;
    while ((rc = sqlite3_step(*stmt)) == SQLITE_ROW)
    {
        auto properties = json_to_properties(col_text(*stmt, 10), {"manufacturer", "lcsc_id", "_pins_json"});
        rows.push_back({col_text(*stmt, 0), col_text(*stmt, 1), col_text(*stmt, 2),
                        col_text(*stmt, 3), col_text(*stmt, 4), col_text(*stmt, 5),
                        path_from_utf8(col_text(*stmt, 6)), col_text(*stmt, 7),
                        std::move(properties["manufacturer"]), std::move(properties["lcsc_id"]),
                        col_text(*stmt, 8), std::move(properties["_pins_json"]), col_int(*stmt, 9)});
    }
    if (rc != SQLITE_DONE) return std::unexpected(symbol_query_error(db_));
    return rows;
}

struct SqlSortSpec {
    const char* expr;
    bool numeric;
};

SqlSortSpec resolve_symbol_sort(const std::string& sort_by) {
    if (sort_by == "pins") return {"COALESCE(s.pin_count, 0)", true};
    if (sort_by == "type") return {"COALESCE(s.component_type, '')", false};
    if (sort_by == "footprint") return {"COALESCE(s.footprint_ref, '')", false};
    if (sort_by == "mpn") return {"COALESCE(s.mpn, '')", false};
    return {"s.name", false};
}

std::string symbol_order_by(const SymbolQueryFilter& filter) {
    const auto spec = resolve_symbol_sort(filter.sort_by);
    return std::string(" ORDER BY ") + spec.expr + (filter.sort_desc ? " DESC" : " ASC") + ", s.id ASC";
}

util::Result<std::vector<SymbolSummaryRow>> SymbolRepository::page_summaries(
    const SymbolQueryFilter& filter, int64_t offset, int64_t limit) const {
    const std::string suffix = symbol_order_by(filter) + " LIMIT :limit OFFSET :offset";
    auto stmt = prepare_symbol_query(
        db_, filter,
        "s.id, s.library_id, s.name, s.default_value, s.footprint_ref, "
        "s.pin_count, s.mpn, s.component_type, COALESCE(c.locked, 0), "
        "s.is_power, s.reference_prefix, "
        "CASE WHEN s.is_power = 0 AND COALESCE(s.footprint_ref, '') = '' "
        "AND INSTR(COALESCE(s.properties_json, ''), '_on_board') > 0 "
        "AND json_valid(s.properties_json) "
        "THEN COALESCE(json_extract(s.properties_json, '$._on_board'), '') ELSE '' END",
        suffix, true);
    if (!stmt)
        return std::unexpected(stmt.error());
    bind_page(*stmt, offset, limit);

    std::vector<SymbolSummaryRow> rows;
    int rc;
    while ((rc = sqlite3_step(*stmt)) == SQLITE_ROW)
    {
        auto& row = rows.emplace_back();
        auto& sym = row.symbol;
        sym.set_id(col_text(*stmt, 0));
        sym.set_library_id(col_text(*stmt, 1));
        sym.set_name(col_text(*stmt, 2));
        sym.set_default_value(col_text(*stmt, 3));
        sym.set_footprint(col_text(*stmt, 4));
        const int pins = col_int(*stmt, 5);
        if (pins > 0)
            sym.set_property("_pin_count", std::to_string(pins));
        sym.set_mpn(col_text(*stmt, 6));
        sym.component_type_id = col_text(*stmt, 7);
        row.locked = col_int(*stmt, 8) != 0;
        sym.set_power(col_int(*stmt, 9) != 0);
        sym.set_reference_prefix(col_text(*stmt, 10));
        auto on_board = col_text(*stmt, 11);
        if (!on_board.empty())
            sym.set_property("_on_board", std::move(on_board));
    }
    if (rc != SQLITE_DONE)
        return std::unexpected(symbol_query_error(db_));
    return rows;
}

util::Result<std::vector<core::Uuid>> SymbolRepository::page_ids(
    const SymbolQueryFilter& filter, int64_t offset, int64_t limit) const {
    const std::string suffix = symbol_order_by(filter) + " LIMIT :limit OFFSET :offset";
    auto stmt = prepare_symbol_query(db_, filter, "s.id", suffix);
    if (!stmt)
        return std::unexpected(stmt.error());
    bind_page(*stmt, offset, limit);
    return read_symbol_ids(db_, *stmt);
}

util::Result<std::vector<SymbolMembership>> SymbolRepository::match_ids(
    const SymbolQueryFilter& filter, const std::vector<core::Uuid>& ids) const {
    if (ids.empty())
        return std::vector<SymbolMembership>{};
    const std::string suffix = " AND s.id IN (SELECT value FROM json_each(:ids))" + symbol_order_by(filter);
    auto stmt = prepare_symbol_query(db_, filter, "s.id, COALESCE(c.locked, 0)", suffix, true);
    if (!stmt)
        return std::unexpected(stmt.error());
    bind_text(*stmt, sqlite3_bind_parameter_index(*stmt, ":ids"), nlohmann::json(ids).dump());
    std::vector<SymbolMembership> members;
    int rc;
    while ((rc = sqlite3_step(*stmt)) == SQLITE_ROW)
        members.push_back({col_text(*stmt, 0), col_int(*stmt, 1) != 0});
    if (rc != SQLITE_DONE)
        return std::unexpected(symbol_query_error(db_));
    return members;
}

util::Result<std::optional<int64_t>> SymbolRepository::locate_summary(
    const SymbolQueryFilter& filter, const core::Uuid& id) const {
    const auto spec = resolve_symbol_sort(filter.sort_by);
    auto target = prepare_symbol_query(db_, filter, spec.expr, " AND s.id = :target");
    if (!target)
        return std::unexpected(target.error());
    bind_text(*target, sqlite3_bind_parameter_index(*target, ":target"), id);
    int rc = sqlite3_step(*target);
    if (rc == SQLITE_DONE)
        return std::nullopt;
    if (rc != SQLITE_ROW)
        return std::unexpected(symbol_query_error(db_));

    const char* op = filter.sort_desc ? ">" : "<";
    const std::string pred = std::string(" AND (") + spec.expr + " " + op + " :val OR (" +
                             spec.expr + " = :val AND s.id < :id))";
    auto before = prepare_symbol_query(db_, filter, "COUNT(*)", pred);
    if (!before)
        return std::unexpected(before.error());
    const int val_idx = sqlite3_bind_parameter_index(*before, ":val");
    if (spec.numeric)
        sqlite3_bind_int64(*before, val_idx, sqlite3_column_int64(*target, 0));
    else
        bind_text(*before, val_idx, col_text(*target, 0));
    bind_text(*before, sqlite3_bind_parameter_index(*before, ":id"), id);
    if (sqlite3_step(*before) != SQLITE_ROW)
        return std::unexpected(symbol_query_error(db_));
    return sqlite3_column_int64(*before, 0);
}

util::Result<std::vector<std::pair<std::string, int64_t>>> SymbolRepository::count_summary_types(
    const SymbolQueryFilter& filter) const {
    auto stmt = prepare_symbol_query(db_, filter, "s.component_type, COUNT(*)", " GROUP BY s.component_type");
    if (!stmt)
        return std::unexpected(stmt.error());
    std::vector<std::pair<std::string, int64_t>> counts;
    int rc;
    int64_t empty_count = 0;
    while ((rc = sqlite3_step(*stmt)) == SQLITE_ROW) {
        auto type = col_text(*stmt, 0);
        auto count = sqlite3_column_int64(*stmt, 1);
        if (type.empty()) empty_count += count;
        else counts.emplace_back(std::move(type), count);
    }
    if (rc != SQLITE_DONE)
        return std::unexpected(symbol_query_error(db_));
    if (empty_count) counts.emplace_back("", empty_count);
    std::sort(counts.begin(), counts.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    return counts;
}

util::Result<std::vector<core::Symbol>> SymbolRepository::find_all_for_check() {
    auto rows = find_for_check({});
    if (!rows) return std::unexpected(rows.error());
    std::vector<core::Symbol> result;
    result.reserve(rows->size());
    for (auto& row : *rows) result.push_back(std::move(row.symbol));
    return result;
}

util::Result<std::vector<CheckSymbolRow>> SymbolRepository::find_for_check(
    const SymbolScope& scope) {
    const SymbolQueryFilter filter{
        .library_id = scope.library_id,
        .component_library_id = scope.component_library_id,
    };
    auto stmt = prepare_symbol_query(
        db_, filter,
        "s.id, s.library_id, s.name, s.footprint_ref, s.is_power, "
        "s.reference_prefix, s.component_type, "
        "CASE WHEN s.is_power = 0 AND COALESCE(s.footprint_ref, '') = '' "
        "AND INSTR(COALESCE(s.properties_json, ''), '_on_board') > 0 "
        "AND json_valid(s.properties_json) "
        "THEN COALESCE(json_extract(s.properties_json, '$._on_board'), '') ELSE '' END, "
        "COALESCE(l.name, ''), COALESCE(l.component_library_id, '')",
        " ORDER BY s.name, s.id", true);
    if (!stmt) return std::unexpected(stmt.error());

    std::vector<CheckSymbolRow> result;
    int rc;
    while ((rc = sqlite3_step(*stmt)) == SQLITE_ROW) {
        auto& row = result.emplace_back();
        auto& sym = row.symbol;
        sym.set_id(col_text(*stmt, 0));
        sym.set_library_id(col_text(*stmt, 1));
        sym.set_name(col_text(*stmt, 2));
        sym.set_footprint(col_text(*stmt, 3));
        sym.set_power(col_int(*stmt, 4) != 0);
        sym.set_reference_prefix(col_text(*stmt, 5));
        sym.component_type_id = col_text(*stmt, 6);
        auto on_board = col_text(*stmt, 7);
        if (!on_board.empty()) sym.set_property("_on_board", std::move(on_board));
        row.library_name = col_text(*stmt, 8);
        row.component_library_id = col_text(*stmt, 9);
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols for check step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Symbol>> SymbolRepository::find_for_matching(size_t limit) {
    // 判分只用 name / footprint / 电源标记 / 引脚数；属性 JSON 与引脚定义都不读。
    std::string sql =
        "SELECT id, name, footprint_ref, is_power, pin_count FROM symbols ORDER BY name";
    if (limit > 0) sql += " LIMIT ?1";

    std::vector<core::Symbol> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols for matching prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    if (limit > 0) sqlite3_bind_int(stmt, 1, static_cast<int>(limit));

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        core::Symbol sym;
        sym.set_id(col_text(stmt, 0));
        sym.set_name(col_text(stmt, 1));
        sym.set_footprint(col_text(stmt, 2));
        sym.set_power(col_int(stmt, 3) != 0);
        const int pins = col_int(stmt, 4);
        if (pins > 0) sym.set_property("_pin_count", std::to_string(pins));
        result.push_back(std::move(sym));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols for matching step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<MatchingSymbolRow>> SymbolRepository::find_for_footprint_matching(
    const SymbolScope& scope) {
    const SymbolQueryFilter filter{
        .library_id = scope.library_id,
        .component_library_id = scope.component_library_id,
    };
    auto stmt = prepare_symbol_query(
        db_, filter,
        "s.id, s.library_id, s.name, s.default_value, s.mpn, s.description, "
        "s.footprint_ref, s.is_power, s.reference_prefix, s.pin_count, s.component_type, "
        "CASE WHEN s.is_power = 0 AND COALESCE(s.footprint_ref, '') = '' "
        "AND INSTR(COALESCE(s.properties_json, ''), '_on_board') > 0 "
        "AND json_valid(s.properties_json) "
        "THEN COALESCE(json_extract(s.properties_json, '$._on_board'), '') ELSE '' END, "
        "CASE WHEN INSTR(COALESCE(s.properties_json, ''), 'ki_fp_filters') > 0 "
        "AND json_valid(s.properties_json) "
        "THEN COALESCE(json_extract(s.properties_json, '$.ki_fp_filters'), '') ELSE '' END, "
        "COALESCE(l.name, ''), COALESCE(l.component_library_id, ''), COALESCE(c.locked, 0)",
        " ORDER BY s.name, s.id", true);
    if (!stmt) return std::unexpected(stmt.error());

    std::vector<MatchingSymbolRow> result;
    int rc;
    while ((rc = sqlite3_step(*stmt)) == SQLITE_ROW) {
        auto& row = result.emplace_back();
        auto& sym = row.symbol;
        sym.set_id(col_text(*stmt, 0));
        sym.set_library_id(col_text(*stmt, 1));
        sym.set_name(col_text(*stmt, 2));
        sym.set_default_value(col_text(*stmt, 3));
        sym.set_mpn(col_text(*stmt, 4));
        sym.set_description(col_text(*stmt, 5));
        sym.set_footprint(col_text(*stmt, 6));
        sym.set_power(col_int(*stmt, 7) != 0);
        sym.set_reference_prefix(col_text(*stmt, 8));
        const int pins = col_int(*stmt, 9);
        if (pins > 0) sym.set_property("_pin_count", std::to_string(pins));
        sym.component_type_id = col_text(*stmt, 10);
        auto on_board = col_text(*stmt, 11);
        if (!on_board.empty()) sym.set_property("_on_board", std::move(on_board));
        auto fp_filters = col_text(*stmt, 12);
        if (!fp_filters.empty()) sym.set_property("ki_fp_filters", std::move(fp_filters));
        row.library_name = col_text(*stmt, 13);
        row.component_library_id = col_text(*stmt, 14);
        row.locked = col_int(*stmt, 15) != 0;
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols for footprint matching step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<SymbolRepository::FootprintReferenceRow>>
SymbolRepository::find_footprint_references() {
    std::vector<FootprintReferenceRow> rows;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, "SELECT id, name, footprint_ref FROM symbols",
                                -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol footprint references prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back({col_text(stmt, 0), col_text(stmt, 1), col_text(stmt, 2)});
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol footprint references step: " + std::string(sqlite3_errmsg(db_))));
    }
    return rows;
}

util::Result<std::unordered_map<std::string, int>> SymbolRepository::count_by_library() const {
    std::unordered_map<std::string, int> counts;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, "SELECT library_id, COUNT(*) FROM symbols GROUP BY library_id",
                                -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Count symbols by library prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        counts.emplace(col_text(stmt, 0), col_int(stmt, 1));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Count symbols by library step: " + std::string(sqlite3_errmsg(db_))));
    }
    return counts;
}

util::Result<std::vector<core::Symbol>> SymbolRepository::search(
    const std::string& keyword, const core::Uuid& library_id) {
    const std::string sql = std::string(
        "SELECT id, library_id, name, lib_id, default_value, footprint_ref, "
        "datasheet, description, mpn, reference_prefix, is_power, pin_count, "
        "component_type, package_type, properties_json, Kicad_Forge_ID, Pre_Kicad_Forge_ID "
        "FROM symbols WHERE ") +
        (library_id.empty() ? "" : "library_id = ?4 AND ") +
        "(name LIKE ?1 OR description LIKE ?2 OR mpn LIKE ?3) "
        "ORDER BY name";

    std::vector<core::Symbol> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Search symbols prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    std::string pattern = "%" + keyword + "%";
    bind_text(stmt, 1, pattern);
    bind_text(stmt, 2, pattern);
    bind_text(stmt, 3, pattern);
    if (!library_id.empty()) bind_text(stmt, 4, library_id);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_symbol(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Search symbols step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<bool> SymbolRepository::is_library_locked(const core::Uuid& id) const {
    const char* sql = "SELECT COALESCE(c.locked, 0) FROM symbols s "
                      "LEFT JOIN libraries l ON l.id = s.library_id "
                      "LEFT JOIN component_libraries c ON c.id = l.component_library_id "
                      "WHERE s.id = ?1";
    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr) != SQLITE_OK)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Read symbol lock state: " + std::string(sqlite3_errmsg(db_))));
    bind_text(stmt, 1, id);
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) return col_int(stmt, 0) != 0;
    if (rc == SQLITE_DONE)
        return std::unexpected(util::Error::make<Kind::NotFound>("Symbol not found: " + id));
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Read symbol lock state: " + std::string(sqlite3_errmsg(db_))));
}

namespace
{
util::Result<int> count_rows(sqlite3* db, const char* sql)
{
    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db, sql, -1, stmt.ref(), nullptr) != SQLITE_OK ||
        sqlite3_step(stmt) != SQLITE_ROW)
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Count rows: " + std::string(sqlite3_errmsg(db))));
    return sqlite3_column_int(stmt, 0);
}
}  // namespace

int SymbolRepository::count() const {
    return count_checked().value_or(0);
}

util::Result<int> SymbolRepository::count_checked() const {
    return count_rows(db_, "SELECT COUNT(*) FROM symbols");
}

// ============================================================
// FootprintRepository
// ============================================================

// 所有封装查询共用的列顺序（row_to_footprint 按下标读取）
static constexpr char kFootprintColumns[] =
    "id, name, library_path, description, tags, pad_count, courtyard_w, courtyard_h, "
    "package_type, properties_json, source_key, footprint_lib_name";

core::Footprint FootprintRepository::row_to_footprint(sqlite3_stmt* stmt) const {
    core::Footprint fp;
    // Column order:
    // 0:id  1:name  2:library_path  3:description  4:tags
    // 5:pad_count  6:courtyard_w  7:courtyard_h  8:package_type
    // 9:properties_json
    fp.set_id(col_text(stmt, 0));
    fp.set_name(col_text(stmt, 1));
    fp.set_library_path(col_text(stmt, 2));
    fp.set_description(col_text(stmt, 3));
    fp.set_tags(col_text(stmt, 4));
    // pad_count at index 5：pads_ 不从这里重建，但计数不能因此回读成 0
    int db_pad_count = col_int(stmt, 5);
    fp.courtyard_width  = col_double(stmt, 6);
    fp.courtyard_height = col_double(stmt, 7);
    fp.package_type_id = col_text(stmt, 8);
    for (auto& [k, v] : json_to_properties(col_text(stmt, 9))) fp.set_property(k, v);
    // 与 Symbol 的 _pin_count 同一套回退：只有 pads_ 没被还原时才用它
    if (fp.pad_count() == 0 && db_pad_count > 0)
        fp.set_property("_pad_count", std::to_string(db_pad_count));
    fp.set_source_key(col_text(stmt, 10));
    fp.set_footprint_lib_name(col_text(stmt, 11));
    return fp;
}

util::Result<core::Footprint> FootprintRepository::insert(
    const core::Footprint& fp) {
    auto props_json = properties_to_json(fp.properties());
    if (!props_json)
        return std::unexpected(props_json.error());

    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "INSERT OR IGNORE INTO footprints (id, name, library_path, description, tags, "
        "pad_count, courtyard_w, courtyard_h, package_type, properties_json, "
        "source_key, footprint_lib_name) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)";

    core::Footprint f = fp;
    if (f.id().empty()) f.set_id(make_uuid());

    {
        StmtLease stmt(db_, session_, insert_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert footprint prepare"));
        const bool bound =
            bind_text(stmt, 1, f.id()) &&
            bind_text(stmt, 2, f.name()) &&
            bind_text(stmt, 3, f.library_path()) &&
            bind_text(stmt, 4, f.description()) &&
            bind_text(stmt, 5, f.tags()) &&
            bind_int(stmt, 6, f.pad_count()) &&
            bind_double(stmt, 7, f.courtyard_width) &&
            bind_double(stmt, 8, f.courtyard_height) &&
            bind_text(stmt, 9, f.package_type_id) &&
            bind_text(stmt, 10, *props_json) &&
            bind_text_nullable(stmt, 11, f.source_key()) &&
            bind_text(stmt, 12, f.footprint_lib_name());
        if (!bound)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert footprint bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert footprint step"));
        if (sqlite3_changes(db_) != 1) {
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Insert footprint ignored (duplicate key or constraint): " + f.name()));
        }
    }
    if (auto committed = tx.finish(); !committed)
        return std::unexpected(committed.error());
    return f;
}

util::Result<core::Footprint> FootprintRepository::find_by_source_key(
    const std::string& key) {
    if (key.empty()) {
        return std::unexpected(util::Error::make<Kind::NotFound>("Footprint has no source key"));
    }
    std::string sql =
        std::string("SELECT ") + kFootprintColumns + " FROM footprints WHERE source_key = ?1";

    ScopedStmt stmt;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr) != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprint by source key prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return row_to_footprint(stmt);
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprint by source key step: " + std::string(sqlite3_errmsg(db_))));
    }
    return std::unexpected(util::Error::make<Kind::NotFound>("Footprint not found: " + key));
}

util::Result<core::Footprint> FootprintRepository::resolve_legacy_reference(
    const std::string& library, const std::string& name) {
    if (name.empty()) {
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Footprint reference needs a name"));
    }
    auto rows = find_all();
    if (!rows) return std::unexpected(rows.error());

    std::vector<core::Footprint> matches;
    for (const auto& fp : *rows) {
        if (fp.name() != name) continue;
        if (!library.empty()) {
            // 路径文本是 UTF-8：窄串转换会把中文目录名变成乱码，永远匹配不上
            auto parent = path_to_utf8(path_from_utf8(fp.library_path()).parent_path().stem());
            if (parent != library) continue;
        }
        matches.push_back(fp);
    }
    if (matches.empty()) {
        return std::unexpected(util::Error::make<Kind::NotFound>(
            "No registered footprint matches " + (library.empty() ? name : library + ":" + name)));
    }
    if (matches.size() > 1) {
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Footprint reference is ambiguous (" + std::to_string(matches.size()) +
            " matches for " + (library.empty() ? name : library + ":" + name) +
            "); pass an explicit footprint id"));
    }
    return matches.front();
}

util::Result<void> FootprintRepository::update(const core::Footprint& fp) {
    auto props_json = properties_to_json(fp.properties());
    if (!props_json)
        return std::unexpected(props_json.error());

    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "UPDATE footprints SET name=?1, description=?2, tags=?3, "
        "pad_count=?4, package_type=?5, properties_json=?6, library_path=?8, "
        "source_key=?9, footprint_lib_name=?10 WHERE id=?7";

    {
        StmtLease stmt(db_, session_, update_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Update footprint prepare"));
        const bool bound =
            bind_text(stmt, 1, fp.name()) &&
            bind_text(stmt, 2, fp.description()) &&
            bind_text(stmt, 3, fp.tags()) &&
            bind_int(stmt, 4, fp.pad_count()) &&
            bind_text(stmt, 5, fp.package_type_id) &&
            bind_text(stmt, 6, *props_json) &&
            bind_text(stmt, 7, fp.id()) &&
            bind_text(stmt, 8, fp.library_path()) &&
            bind_text_nullable(stmt, 9, fp.source_key()) &&
            bind_text(stmt, 10, fp.footprint_lib_name());
        if (!bound)
            return std::unexpected(make_repo_sqlite_error(db_, "Update footprint bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Update footprint step"));
        if (sqlite3_changes(db_) != 1) {
            return std::unexpected(util::Error::make<Kind::NotFound>(
                "Footprint not found for update: " + fp.id()));
        }
    }
    return tx.finish();
}

util::Result<void> FootprintRepository::remove(const core::Uuid& id) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    const char* sql = "DELETE FROM footprints WHERE id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete footprint prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete footprint step: " + std::string(sqlite3_errmsg(db_))));
    }
    return tx.finish();
}

util::Result<core::Footprint> FootprintRepository::find_by_id(
    const core::Uuid& id) {
    std::string sql = std::string("SELECT ") + kFootprintColumns + " FROM footprints WHERE id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprint by id prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return row_to_footprint(stmt);
    }
    if (rc == SQLITE_DONE) {
        return std::unexpected(
            util::Error::make<Kind::NotFound>("Footprint not found: " + id));
    }
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Find footprint by id step: " + std::string(sqlite3_errmsg(db_))));
}

util::Result<core::Footprint> FootprintRepository::find_by_name(
    const std::string& name) {
    std::string sql =
        std::string("SELECT ") + kFootprintColumns + " FROM footprints WHERE name = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprint by name prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, name);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return row_to_footprint(stmt);
    }
    if (rc == SQLITE_DONE) {
        return std::unexpected(
            util::Error::make<Kind::NotFound>("Footprint not found: " + name));
    }
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Find footprint by name step: " + std::string(sqlite3_errmsg(db_))));
}

util::Result<std::vector<core::Footprint>> FootprintRepository::find_all() {
    std::string sql =
        std::string("SELECT ") + kFootprintColumns + " FROM footprints ORDER BY name";

    std::vector<core::Footprint> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all footprints prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_footprint(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all footprints step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Footprint>> FootprintRepository::find_all_for_index() {
    const char* sql =
        "SELECT id, name, library_path, source_key, footprint_lib_name, pad_count "
        "FROM footprints ORDER BY name";

    std::vector<core::Footprint> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all footprints for index prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        core::Footprint fp;
        fp.set_id(col_text(stmt, 0));
        fp.set_name(col_text(stmt, 1));
        fp.set_library_path(col_text(stmt, 2));
        fp.set_source_key(col_text(stmt, 3));
        fp.set_footprint_lib_name(col_text(stmt, 4));
        const int pads = col_int(stmt, 5);
        if (pads > 0) fp.set_property("_pad_count", std::to_string(pads));
        result.push_back(std::move(fp));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all footprints for index step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Footprint>> FootprintRepository::find_for_matching(size_t limit) {
    // 判分只用 name / 焊盘数；描述、属性 JSON 与焊盘定义都不读。
    std::string sql = "SELECT id, name, pad_count FROM footprints ORDER BY name";
    if (limit > 0) sql += " LIMIT ?1";

    std::vector<core::Footprint> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprints for matching prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    if (limit > 0) sqlite3_bind_int(stmt, 1, static_cast<int>(limit));

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        core::Footprint fp;
        fp.set_id(col_text(stmt, 0));
        fp.set_name(col_text(stmt, 1));
        const int pads = col_int(stmt, 2);
        if (pads > 0) fp.set_property("_pad_count", std::to_string(pads));
        result.push_back(std::move(fp));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprints for matching step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Footprint>> FootprintRepository::search(
    const std::string& keyword) {
    std::string sql = std::string("SELECT ") + kFootprintColumns +
                      " FROM footprints "
                      "WHERE name LIKE ?1 OR description LIKE ?2 OR tags LIKE ?3 "
                      "ORDER BY name";

    std::vector<core::Footprint> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Search footprints prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    std::string pattern = "%" + keyword + "%";
    bind_text(stmt, 1, pattern);
    bind_text(stmt, 2, pattern);
    bind_text(stmt, 3, pattern);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_footprint(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Search footprints step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

int FootprintRepository::count() const {
    return count_checked().value_or(0);
}

util::Result<int> FootprintRepository::count_checked() const {
    return count_rows(db_, "SELECT COUNT(*) FROM footprints");
}

// ============================================================
// Model3DRepository
// ============================================================

core::Model3D Model3DRepository::row_to_model(sqlite3_stmt* stmt) const {
    core::Model3D m;
    // 0:id  1:file_path  2:format  3:description
    // 4:width  5:height  6:depth  7:source
    m.set_id(col_text(stmt, 0));
    m.set_file_path(path_from_utf8(col_text(stmt, 1)));
    m.set_format(col_text(stmt, 2));
    m.set_description(col_text(stmt, 3));
    m.width  = col_double(stmt, 4);
    m.height = col_double(stmt, 5);
    m.depth  = col_double(stmt, 6);
    m.set_source(col_text(stmt, 7));
    return m;
}

util::Result<core::Model3D> Model3DRepository::insert(const core::Model3D& m) {
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "INSERT INTO models_3d (id, file_path, format, description, "
        "width, height, depth, source) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)";

    core::Model3D model = m;
    if (model.id().empty()) model.set_id(make_uuid());

    {
        StmtLease stmt(db_, session_, insert_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert 3D model prepare"));
        const bool bound =
            bind_text(stmt, 1, model.id()) &&
            bind_text(stmt, 2, path_to_utf8(model.file_path())) &&
            bind_text(stmt, 3, model.format()) &&
            bind_text(stmt, 4, model.description()) &&
            bind_double(stmt, 5, model.width) &&
            bind_double(stmt, 6, model.height) &&
            bind_double(stmt, 7, model.depth) &&
            bind_text(stmt, 8, model.source());
        if (!bound)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert 3D model bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Insert 3D model step"));
        if (sqlite3_changes(db_) != 1) {
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Insert 3D model ignored: " + path_to_utf8(model.file_path())));
        }
    }
    if (auto committed = tx.finish(); !committed)
        return std::unexpected(committed.error());
    return model;
}

util::Result<void> Model3DRepository::update(const core::Model3D& m) {
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "UPDATE models_3d SET file_path=?1, format=?2, description=?3, "
        "width=?4, height=?5, depth=?6, source=?7 WHERE id=?8";

    {
        StmtLease stmt(db_, session_, update_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Update 3D model prepare"));
        const bool bound =
            bind_text(stmt, 1, path_to_utf8(m.file_path())) &&
            bind_text(stmt, 2, m.format()) &&
            bind_text(stmt, 3, m.description()) &&
            bind_double(stmt, 4, m.width) &&
            bind_double(stmt, 5, m.height) &&
            bind_double(stmt, 6, m.depth) &&
            bind_text(stmt, 7, m.source()) &&
            bind_text(stmt, 8, m.id());
        if (!bound)
            return std::unexpected(make_repo_sqlite_error(db_, "Update 3D model bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Update 3D model step"));
        if (sqlite3_changes(db_) != 1) {
            return std::unexpected(util::Error::make<Kind::NotFound>(
                "3D model not found for update: " + m.id()));
        }
    }
    return tx.finish();
}

util::Result<void> Model3DRepository::remove(const core::Uuid& id) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    const char* sql = "DELETE FROM models_3d WHERE id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete 3D model prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete 3D model step: " + std::string(sqlite3_errmsg(db_))));
    }
    return tx.finish();
}

util::Result<core::Model3D> Model3DRepository::find_by_id(
    const core::Uuid& id) {
    const char* sql =
        "SELECT id, file_path, format, description, width, height, depth, source "
        "FROM models_3d WHERE id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find 3D model by id prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return row_to_model(stmt);
    }
    if (rc == SQLITE_DONE) {
        return std::unexpected(
            util::Error::make<Kind::NotFound>("3D model not found: " + id));
    }
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Find 3D model by id step: " + std::string(sqlite3_errmsg(db_))));
}

util::Result<core::Model3D> Model3DRepository::find_by_path(
    const std::string& path) {
    const char* sql =
        "SELECT id, file_path, format, description, width, height, depth, source "
        "FROM models_3d WHERE file_path = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find 3D model by path prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, path);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return row_to_model(stmt);
    }
    if (rc == SQLITE_DONE) {
        return std::unexpected(
            util::Error::make<Kind::NotFound>("3D model not found: " + path));
    }
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Find 3D model by path step: " + std::string(sqlite3_errmsg(db_))));
}

util::Result<std::vector<core::Model3D>> Model3DRepository::find_all() {
    const char* sql =
        "SELECT id, file_path, format, description, width, height, depth, source "
        "FROM models_3d ORDER BY file_path";

    std::vector<core::Model3D> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all 3D models prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_model(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all 3D models step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Model3D>> Model3DRepository::find_all_for_index() {
    const char* sql = "SELECT id, file_path FROM models_3d";

    std::vector<core::Model3D> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all 3D models for index prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        core::Model3D model;
        model.set_id(col_text(stmt, 0));
        model.set_file_path(path_from_utf8(col_text(stmt, 1)));
        result.push_back(std::move(model));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all 3D models for index step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Model3D>> Model3DRepository::find_orphans() {
    const char* sql =
        "SELECT m.id, m.file_path, m.format, m.description, "
        "m.width, m.height, m.depth, m.source "
        "FROM models_3d m "
        "LEFT JOIN footprint_model_links fml ON m.id = fml.model_id "
        "WHERE fml.id IS NULL";

    std::vector<core::Model3D> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find orphan 3D models prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_model(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find orphan 3D models step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

int Model3DRepository::count() const {
    return count_checked().value_or(0);
}

util::Result<int> Model3DRepository::count_checked() const {
    return count_rows(db_, "SELECT COUNT(*) FROM models_3d");
}

// ============================================================
// RelationshipRepository
// ============================================================

// --- Symbol ↔ Footprint ---

util::Result<void> RelationshipRepository::link_symbol_to_footprint(
    const core::Uuid& sym_id, const core::Uuid& fp_id,
    const std::string& link_type, double confidence) {
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "INSERT OR REPLACE INTO symbol_footprint_links "
        "(id, symbol_id, footprint_id, link_type, confidence) "
        "VALUES (?1, ?2, ?3, ?4, ?5)";

    {
        StmtLease stmt(db_, session_, link_sym_fp_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Link symbol-footprint prepare"));
        const bool bound =
            bind_text(stmt, 1, make_uuid()) &&
            bind_text(stmt, 2, sym_id) &&
            bind_text(stmt, 3, fp_id) &&
            bind_text(stmt, 4, link_type) &&
            bind_double(stmt, 5, confidence);
        if (!bound)
            return std::unexpected(make_repo_sqlite_error(db_, "Link symbol-footprint bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Link symbol-footprint step"));
        if (sqlite3_changes(db_) != 1)
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Link symbol-footprint ignored"));
    }
    return tx.finish();
}

util::Result<void> RelationshipRepository::unlink_symbol_footprint(
    const core::Uuid& sym_id, const core::Uuid& fp_id) {
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "DELETE FROM symbol_footprint_links "
        "WHERE symbol_id = ?1 AND footprint_id = ?2";

    {
        StmtLease stmt(db_, session_, unlink_sym_fp_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Unlink symbol-footprint prepare"));
        if (!bind_text(stmt, 1, sym_id) || !bind_text(stmt, 2, fp_id))
            return std::unexpected(make_repo_sqlite_error(db_, "Unlink symbol-footprint bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Unlink symbol-footprint step"));
    }
    return tx.finish();
}

util::Result<std::optional<core::Uuid>>
RelationshipRepository::find_footprint_for_symbol(const core::Uuid& sym_id) {
    const char* sql =
        "SELECT footprint_id FROM symbol_footprint_links WHERE symbol_id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprint for symbol prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, sym_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return col_text(stmt, 0);
    }
    if (rc == SQLITE_DONE) {
        return std::nullopt;
    }
    return std::unexpected(util::Error::make<Kind::DbError>(
        "Find footprint for symbol step: " + std::string(sqlite3_errmsg(db_))));
}

util::Result<std::vector<core::Uuid>>
RelationshipRepository::find_symbols_for_footprint(const core::Uuid& fp_id) {
    const char* sql =
        "SELECT symbol_id FROM symbol_footprint_links WHERE footprint_id = ?1";

    std::vector<core::Uuid> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols for footprint prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, fp_id);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(col_text(stmt, 0));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols for footprint step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

// --- Footprint ↔ 3D Model ---

util::Result<void> RelationshipRepository::link_footprint_to_model(
    const core::Uuid& fp_id, const core::Uuid& model_id,
    const std::string& link_type) {
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "INSERT OR REPLACE INTO footprint_model_links "
        "(id, footprint_id, model_id, link_type) VALUES (?1, ?2, ?3, ?4)";

    {
        StmtLease stmt(db_, session_, link_fp_model_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Link footprint-model prepare"));
        const bool bound =
            bind_text(stmt, 1, make_uuid()) &&
            bind_text(stmt, 2, fp_id) &&
            bind_text(stmt, 3, model_id) &&
            bind_text(stmt, 4, link_type);
        if (!bound)
            return std::unexpected(make_repo_sqlite_error(db_, "Link footprint-model bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Link footprint-model step"));
        if (sqlite3_changes(db_) != 1)
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Link footprint-model ignored"));
    }
    return tx.finish();
}

util::Result<std::unordered_map<std::string, std::string>>
RelationshipRepository::find_all_symbol_links() {
    std::unordered_map<std::string, std::string> links;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "SELECT symbol_id, footprint_id FROM symbol_footprint_links",
        -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all symbol links prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    // 只有以 SQLITE_DONE 收尾才算读全：半截清单会让调用方以为「某些符号没有关联」
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        links[col_text(stmt, 0)] = col_text(stmt, 1);
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all symbol links step: " + std::string(sqlite3_errmsg(db_))));
    }
    return links;
}

util::Result<std::vector<RelationshipRepository::SymbolLinkRow>>
RelationshipRepository::find_all_symbol_link_rows() {
    std::vector<SymbolLinkRow> rows;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "SELECT symbol_id, footprint_id, link_type, confidence FROM symbol_footprint_links",
        -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all symbol link rows prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    // 只有以 SQLITE_DONE 收尾才算读全：中途的 step 错误不能当成「表就这些行」，
    // 否则调用方会拿半截清单去重算关联（人工绑定的行可能还没读到）
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back(SymbolLinkRow{col_text(stmt, 0), col_text(stmt, 1), col_text(stmt, 2),
                                    col_double(stmt, 3)});
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all symbol link rows step: " + std::string(sqlite3_errmsg(db_))));
    }
    return rows;
}

util::Result<std::vector<RelationshipRepository::SymbolLinkRow>>
RelationshipRepository::find_symbol_link_rows(const core::Uuid& sym_id) {
    std::vector<SymbolLinkRow> rows;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "SELECT symbol_id, footprint_id, link_type, confidence FROM symbol_footprint_links "
        "WHERE symbol_id = ?1",
        -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol link rows prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    bind_text(stmt, 1, sym_id);
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back(SymbolLinkRow{col_text(stmt, 0), col_text(stmt, 1), col_text(stmt, 2),
                                    col_double(stmt, 3)});
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbol link rows step: " + std::string(sqlite3_errmsg(db_))));
    }
    return rows;
}

util::Result<void> RelationshipRepository::unlink_all_symbol_footprints(    const core::Uuid& sym_id) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "DELETE FROM symbol_footprint_links WHERE symbol_id = ?1",
        -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Unlink all symbol footprints prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    bind_text(stmt, 1, sym_id);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Unlink all symbol footprints step: " + std::string(sqlite3_errmsg(db_))));
    }
    return tx.finish();
}

util::Result<std::unordered_map<std::string, std::vector<std::string>>>
RelationshipRepository::find_all_model_links() {
    std::unordered_map<std::string, std::vector<std::string>> links;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "SELECT footprint_id, model_id FROM footprint_model_links",
        -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all model links prepare: " + std::string(sqlite3_errmsg(db_))));
    }
    // 最终 step 必须是 SQLITE_DONE：中途读错当成「模型表就这些行」，
    // 会让存在性判定把有模型的封装报成 unassigned
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        links[col_text(stmt, 0)].push_back(col_text(stmt, 1));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all model links step: " + std::string(sqlite3_errmsg(db_))));
    }
    return links;
}

util::Result<void> RelationshipRepository::unlink_footprint_model(
    const core::Uuid& fp_id, const core::Uuid& model_id) {
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "DELETE FROM footprint_model_links "
        "WHERE footprint_id = ?1 AND model_id = ?2";

    {
        StmtLease stmt(db_, session_, unlink_fp_model_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Unlink footprint-model prepare"));
        if (!bind_text(stmt, 1, fp_id) || !bind_text(stmt, 2, model_id))
            return std::unexpected(make_repo_sqlite_error(db_, "Unlink footprint-model bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Unlink footprint-model step"));
    }
    return tx.finish();
}

util::Result<std::vector<core::Uuid>>
RelationshipRepository::find_models_for_footprint(const core::Uuid& fp_id) {
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    static constexpr const char* kSql =
        "SELECT model_id FROM footprint_model_links WHERE footprint_id = ?1";

    std::vector<core::Uuid> result;
    StmtLease stmt(db_, session_, find_models_for_fp_stmt_, kSql, reuse_in_outer_tx);
    if (!stmt)
        return std::unexpected(make_repo_sqlite_error(db_, "Find models for footprint prepare"));
    if (!bind_text(stmt, 1, fp_id))
        return std::unexpected(make_repo_sqlite_error(db_, "Find models for footprint bind"));

    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(col_text(stmt, 0));
    }
    if (rc != SQLITE_DONE)
        return std::unexpected(make_repo_sqlite_error(db_, "Find models for footprint step"));
    return result;
}

// --- Bulk queries ---

util::Result<std::vector<core::Uuid>>
RelationshipRepository::find_symbols_without_footprints() {
    const char* sql =
        "SELECT s.id FROM symbols s "
        "LEFT JOIN symbol_footprint_links sfl ON s.id = sfl.symbol_id "
        "WHERE sfl.id IS NULL AND s.is_power = 0";

    std::vector<core::Uuid> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols without footprints prepare: "
            + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(col_text(stmt, 0));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find symbols without footprints step: "
            + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Uuid>>
RelationshipRepository::find_footprints_without_symbols() {
    const char* sql =
        "SELECT f.id FROM footprints f "
        "LEFT JOIN symbol_footprint_links sfl ON f.id = sfl.footprint_id "
        "WHERE sfl.id IS NULL";

    std::vector<core::Uuid> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprints without symbols prepare: "
            + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(col_text(stmt, 0));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprints without symbols step: "
            + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Uuid>>
RelationshipRepository::find_footprints_without_3d_models() {
    const char* sql =
        "SELECT f.id FROM footprints f "
        "LEFT JOIN footprint_model_links fml ON f.id = fml.footprint_id "
        "WHERE fml.id IS NULL";

    std::vector<core::Uuid> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprints without 3D models prepare: "
            + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(col_text(stmt, 0));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find footprints without 3D models step: "
            + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<core::Uuid>>
RelationshipRepository::find_orphan_models() {
    const char* sql =
        "SELECT m.id FROM models_3d m "
        "LEFT JOIN footprint_model_links fml ON m.id = fml.model_id "
        "WHERE fml.id IS NULL";

    std::vector<core::Uuid> result;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find orphan models prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(col_text(stmt, 0));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find orphan models step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

// ============================================================
// ComponentLibraryRepository
// ============================================================

namespace
{
// KiCad official libraries live under <install>/share/kicad
bool is_kicad_official(const std::string& p)
{
    return is_official_kicad_utf8(p);
}
}  // namespace

ComponentLibraryRepository::ComponentLibrary
ComponentLibraryRepository::row_to_library(sqlite3_stmt* stmt) const {
    ComponentLibrary lib;
    lib.id = col_text(stmt, 0);
    lib.name = col_text(stmt, 1);
    lib.symbol_path = col_text(stmt, 2);
    lib.footprint_path = col_text(stmt, 3);
    lib.model_3d_path = col_text(stmt, 4);
    lib.enabled = col_int(stmt, 5) != 0;
    lib.sort_order = col_int(stmt, 6);
    lib.locked = col_int(stmt, 7) != 0;
    lib.is_protected = col_int(stmt, 8) != 0;
    return lib;
}

util::Result<ComponentLibraryRepository::ComponentLibrary>
ComponentLibraryRepository::insert(const ComponentLibrary& lib) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    const char* sql =
        "INSERT INTO component_libraries (id, name, symbol_path, footprint_path, "
        "model_3d_path, enabled, sort_order, locked, protected) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)";

    ComponentLibrary l = lib;
    if (l.id.empty()) l.id = make_uuid();
    l.is_protected = l.is_protected || is_kicad_official(l.symbol_path) ||
                     is_kicad_official(l.footprint_path) || is_kicad_official(l.model_3d_path);
    if (l.is_protected) l.locked = true;

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Insert component library prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, l.id);
    bind_text(stmt, 2, l.name);
    bind_text(stmt, 3, l.symbol_path);
    bind_text(stmt, 4, l.footprint_path);
    bind_text(stmt, 5, l.model_3d_path);
    sqlite3_bind_int(stmt, 6, l.enabled ? 1 : 0);
    sqlite3_bind_int(stmt, 7, l.sort_order);
    sqlite3_bind_int(stmt, 8, l.locked ? 1 : 0);
    sqlite3_bind_int(stmt, 9, l.is_protected ? 1 : 0);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Insert component library step: " + std::string(sqlite3_errmsg(db_))));
    }
    if (auto committed = tx.finish(); !committed)
        return std::unexpected(committed.error());
    return l;
}

util::Result<void> ComponentLibraryRepository::update(const ComponentLibrary& lib) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    const char* sql =
        "UPDATE component_libraries SET name=?1, symbol_path=?2, footprint_path=?3, "
        "model_3d_path=?4, enabled=?5, sort_order=?6, locked=?8, protected=?9 WHERE id=?7";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Update component library prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, lib.name);
    bind_text(stmt, 2, lib.symbol_path);
    bind_text(stmt, 3, lib.footprint_path);
    bind_text(stmt, 4, lib.model_3d_path);
    sqlite3_bind_int(stmt, 5, lib.enabled ? 1 : 0);
    sqlite3_bind_int(stmt, 6, lib.sort_order);
    bind_text(stmt, 7, lib.id);
    sqlite3_bind_int(stmt, 8, lib.locked ? 1 : 0);
    sqlite3_bind_int(stmt, 9, lib.is_protected ? 1 : 0);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Update component library step: " + std::string(sqlite3_errmsg(db_))));
    }
    return tx.finish();
}

util::Result<void> ComponentLibraryRepository::remove(const std::string& id) {
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    const char* sql = "DELETE FROM component_libraries WHERE id = ?1";

    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete component library prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    bind_text(stmt, 1, id);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Delete component library step: " + std::string(sqlite3_errmsg(db_))));
    }
    return tx.finish();
}

util::Result<std::vector<ComponentLibraryRepository::ComponentLibrary>>
ComponentLibraryRepository::find_all() {
    const char* sql =
        "SELECT id, name, symbol_path, footprint_path, model_3d_path, "
        "enabled, sort_order, locked, protected FROM component_libraries "
        "ORDER BY sort_order, name";

    std::vector<ComponentLibrary> result;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all component libraries prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_library(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find all component libraries step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

util::Result<std::vector<ComponentLibraryRepository::ComponentLibrary>>
ComponentLibraryRepository::find_enabled() {
    const char* sql =
        "SELECT id, name, symbol_path, footprint_path, model_3d_path, "
        "enabled, sort_order FROM component_libraries "
        "WHERE enabled = 1 ORDER BY sort_order, name";

    std::vector<ComponentLibrary> result;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_, sql, -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find enabled component libraries prepare: " + std::string(sqlite3_errmsg(db_))));
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        result.push_back(row_to_library(stmt));
    }
    if (rc != SQLITE_DONE) {
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Find enabled component libraries step: " + std::string(sqlite3_errmsg(db_))));
    }
    return result;
}

int ComponentLibraryRepository::count() const {
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "SELECT COUNT(*) FROM component_libraries", -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK) return 0;
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) return sqlite3_column_int(stmt, 0);
    return 0;
}

// ============================================================
// ImportedFilesRepository
// ============================================================

util::Result<std::optional<int64_t>> ImportedFilesRepository::find_mtime(
    const std::string& path)
{
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "SELECT mtime FROM imported_files WHERE file_path=?", -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK)
        return std::unexpected(make_repo_sqlite_error(db_, "Find imported mtime prepare"));
    if (!bind_text(stmt, 1, path))
        return std::unexpected(make_repo_sqlite_error(db_, "Find imported mtime bind"));
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        return std::optional<int64_t>{sqlite3_column_int64(stmt, 0)};
    if (rc != SQLITE_DONE)
        return std::unexpected(make_repo_sqlite_error(db_, "Find imported mtime step"));
    return std::optional<int64_t>{};
}

util::Result<void> ImportedFilesRepository::upsert(const std::string& path, int64_t mtime)
{
    const bool reuse_in_outer_tx = session_ != nullptr && session_->in_transaction();
    DbSession::ScopedWriteTransaction tx(session_);
    if (auto started = tx.start(); !started)
        return std::unexpected(started.error());

    static constexpr const char* kSql =
        "INSERT INTO imported_files(file_path, mtime) VALUES(?1,?2) "
        "ON CONFLICT(file_path) DO UPDATE SET mtime=excluded.mtime";

    {
        StmtLease stmt(db_, session_, upsert_stmt_, kSql, reuse_in_outer_tx);
        if (!stmt)
            return std::unexpected(make_repo_sqlite_error(db_, "Upsert imported_files prepare"));
        if (!bind_text(stmt, 1, path) || !bind_int64(stmt, 2, mtime))
            return std::unexpected(make_repo_sqlite_error(db_, "Upsert imported_files bind"));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            return std::unexpected(make_repo_sqlite_error(db_, "Upsert imported_files step"));
        if (sqlite3_changes(db_) != 1) {
            return std::unexpected(util::Error::make<Kind::DbError>(
                "Upsert imported_files ignored: " + path));
        }
    }
    return tx.finish();
}

util::Result<std::unordered_map<std::string, int64_t>> ImportedFilesRepository::all()
{
    std::unordered_map<std::string, int64_t> map;
    ScopedStmt stmt;
    int rc = sqlite3_prepare_v2(db_,
        "SELECT file_path, mtime FROM imported_files", -1, stmt.ref(), nullptr);
    if (rc != SQLITE_OK)
        return std::unexpected(make_repo_sqlite_error(db_, "Read imported files prepare"));
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        map[col_text(stmt, 0)] = sqlite3_column_int64(stmt, 1);
    }
    if (rc != SQLITE_DONE)
        return std::unexpected(make_repo_sqlite_error(db_, "Read imported files step"));
    return map;
}

}  // namespace kforge::storage
