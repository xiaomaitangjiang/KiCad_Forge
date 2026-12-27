#pragma once

#include <cstdint>
#include <vector>
#include <optional>
#include <string>
#include <utility>
#include <unordered_map>

struct sqlite3;
struct sqlite3_stmt;

#include "core/db/db_session.h"
#include "core/db/source_key.h"
#include "core/model/types.h"
#include "core/model/symbol.h"
#include "core/model/footprint.h"
#include "core/model/model_3d.h"
#include "core/model/component.h"
#include "util/error.h"

namespace kforge::storage {

namespace detail {
void finalize_reusable_stmt(sqlite3_stmt* stmt) noexcept;

/// 同一连接、同线程、同一显式事务内复用的 sqlite3_stmt 槽位；离开仓储作用域自动 finalize。
struct ReusableStmt {
    sqlite3_stmt* stmt{nullptr};
    std::uint64_t tx_id{0};

    ReusableStmt() = default;
    ~ReusableStmt() { reset(); }
    ReusableStmt(const ReusableStmt&) = delete;
    ReusableStmt& operator=(const ReusableStmt&) = delete;
    ReusableStmt(ReusableStmt&& other) noexcept
        : stmt(std::exchange(other.stmt, nullptr)), tx_id(std::exchange(other.tx_id, 0)) {}
    ReusableStmt& operator=(ReusableStmt&& other) noexcept {
        if (this != &other) {
            reset();
            stmt = std::exchange(other.stmt, nullptr);
            tx_id = std::exchange(other.tx_id, 0);
        }
        return *this;
    }

    void reset() noexcept {
        if (stmt != nullptr) {
            finalize_reusable_stmt(stmt);
            stmt = nullptr;
        }
        tx_id = 0;
    }
};
}  // namespace detail

/// @brief Keyword, foreign-key, and sort parameters accepted by repository queries.
struct SymbolQueryFilter {
    std::string keyword;
    std::string library_id;
    std::string component_library_id;
    std::string type_id;
    std::string sort_by{"name"};
    bool sort_desc{false};
};

/// @brief Restricts a query to one component library and/or symbol library.
struct SymbolScope {
    std::string component_library_id;
    std::string library_id;

    /// @brief Validates that the referenced libraries exist and are accessible.
    /// @param session Database session used for the checks.
    /// @return Success or the first validation error.
    util::Result<void> validate(const DbSession& session) const;
    util::Result<void> validate(const ReadSnapshot& snapshot) const;
    /// @brief Tests whether a (package, library) pair belongs to this scope.
    /// @param package Component library id.
    /// @param library Symbol library id.
    /// @return `true` when the pair matches the configured scope.
    bool contains(const std::string& package, const std::string& library) const;
};

/// @brief Aggregate classification counters.
struct ClassificationCounts {
    int total{};
    int protected_count{};
};

/// @brief One symbol row returned by classification queries.
struct ClassificationRow {
    core::Symbol symbol;
    std::string component_library_id;
};

/// @brief One duplicate-scan row with its precomputed display fields.
struct DuplicateSymbolRow {
    std::string id, name, library_id, library_name, component_library_id, component_library_name;
    std::filesystem::path file_path;
    std::string mpn, manufacturer, lcsc_id, footprint, pins;
    int pin_count{};
};

/// @brief Lightweight symbol row used by list pages.
struct SymbolSummaryRow {
    core::Symbol symbol;
    bool locked{};
};

/// @brief Symbol row returned for correspondence checking with library context.
struct CheckSymbolRow {
    core::Symbol symbol;
    std::string library_name;
    std::string component_library_id;
};

/// @brief Symbol row returned for rule-based footprint matching.
struct MatchingSymbolRow {
    core::Symbol symbol;
    std::string library_name;
    std::string component_library_id;
    bool locked{};
};

/// @brief Membership result used by bulk selection queries.
struct SymbolMembership {
    core::Uuid id;
    bool locked{};
};

// ============================================================
// LibraryRepository — CRUD for libraries
// ============================================================

/// @brief CRUD repository for library metadata.
class LibraryRepository {
public:
    // 借用 session 的连接；仓储不得比 session 活得久
    explicit LibraryRepository(DbSession& session) : db_(session.handle()), session_(&session) {}
    explicit LibraryRepository(const DbSession& session) : db_(session.handle()) {}
    explicit LibraryRepository(const ReadSnapshot& snapshot) : db_(snapshot.handle()) {}

    /// 身份是来源键（同名不同来源是两行）；虚拟库（来源键为空）按 UUID 落行
    util::Result<core::LibraryMeta> insert(const core::LibraryMeta& lib);
    util::Result<core::LibraryMeta> find_by_source_key(const std::string& source_key);
    /// 命中同一来源则保留 UUID 并刷新名称/路径/归属，否则插入
    util::Result<core::LibraryMeta> upsert_by_source_key(const core::LibraryMeta& lib);
    util::Result<std::vector<core::LibraryMeta>> find_all();
    util::Result<void> remove(const core::Uuid& id);
    [[nodiscard]] int count() const;

private:
    sqlite3* db_;
    DbSession* session_{nullptr};
};

// ============================================================
// SymbolRepository — CRUD for symbols
// ============================================================
/// @brief CRUD repository for symbols.
class SymbolRepository {
public:
    explicit SymbolRepository(DbSession& session) : db_(session.handle()), session_(&session) {}
    explicit SymbolRepository(const DbSession& session) : db_(session.handle()) {}
    explicit SymbolRepository(const ReadSnapshot& snapshot) : db_(snapshot.handle()) {}

    util::Result<core::Symbol> insert(const core::Symbol& sym);
    util::Result<void> update(const core::Symbol& sym);
    /// @brief CAS-updates only the component_type column.
    ///
    /// 当前值（NULL 视同空串）必须仍等于 expected_type_id，且与新值不同才写。
    /// 返回 false = 0 行受影响：行已删除，或类型已被并发改写 ——
    /// 调用方应当跳过，而不是拿旧快照整行 update 覆盖其它列。
    /// @param id Symbol id.
    /// @param expected_type_id Current type id expected in the row.
    /// @param new_type_id Type id to write.
    /// @return `true` when the row was updated.
    util::Result<bool> update_component_type_if_current(const core::Uuid& id,
                                                       const std::string& expected_type_id,
                                                       const std::string& new_type_id);
    util::Result<void> remove(const core::Uuid& id);
    util::Result<core::Symbol> find_by_id(const core::Uuid& id);
    util::Result<ClassificationCounts> classification_counts(const SymbolScope& scope);
    util::Result<std::vector<ClassificationRow>> classification_rows(
        const SymbolScope& scope, bool unclassified_only, std::size_t limit,
        const std::optional<std::pair<std::string, std::string>>& after = {});
    util::Result<ClassificationRow> classification_row(const core::Uuid& id);
    util::Result<std::vector<DuplicateSymbolRow>> duplicate_scan_rows(
        const SymbolScope& scope, const std::string& after_id, std::size_t limit);
    util::Result<bool> is_library_locked(const core::Uuid& id) const;
    util::Result<core::Symbol> find_by_name(const std::string& name);
    util::Result<std::vector<core::Symbol>> find_by_library(const core::Uuid& lib_id);
    struct ImportIdentity {
        std::string id, component_type_id, package_type_id, kf_id, pre_kf_id;
    };
    util::Result<std::unordered_map<std::string, ImportIdentity>> import_identities_by_name(
        const core::Uuid& library_id);
    util::Result<std::vector<core::Symbol>> find_all();
    /// @brief 列表页只读显示字段。
    ///
    /// 跳过 properties_json（80MB 级）与描述/KF ID，其余字段与
    /// find_all/search 完全一致（pin_count 由列回填）。
    util::Result<std::vector<core::Symbol>> find_summaries(const std::string& keyword,
                                                           const core::Uuid& library_id = "");
    util::Result<int64_t> count_summaries(const SymbolQueryFilter& filter) const;
    util::Result<std::vector<SymbolSummaryRow>> page_summaries(const SymbolQueryFilter& filter,
                                                             int64_t offset, int64_t limit) const;
    util::Result<std::vector<core::Uuid>> page_ids(const SymbolQueryFilter& filter,
                                                  int64_t offset, int64_t limit) const;
    util::Result<std::vector<SymbolMembership>> match_ids(const SymbolQueryFilter& filter,
                                                         const std::vector<core::Uuid>& ids) const;
    util::Result<std::optional<int64_t>> locate_summary(const SymbolQueryFilter& filter,
                                                       const core::Uuid& id) const;
    util::Result<std::vector<std::pair<std::string, int64_t>>> count_summary_types(
        const SymbolQueryFilter& filter) const;
    /// 对应关系检查只读身份/名称/封装引用/电源标记，跳过属性 JSON 与引脚定义。
    util::Result<std::vector<core::Symbol>> find_all_for_check();
    /// 带库归属上下文与作用域过滤的检查查询，用于统一检查口径与问题定位。
    util::Result<std::vector<CheckSymbolRow>> find_for_check(const SymbolScope& scope = {});
    /// 自动匹配候选：只读判分所需字段，并在 SQL 层截断。
    /// limit == 0 表示不截断；排序与 find_all 一致（name）。
    util::Result<std::vector<core::Symbol>> find_for_matching(size_t limit);
    /// 外部 JSON 规则引擎自动封装匹配查询（支持库作用域、读取 ki_fp_filters 与锁定状态）。
    util::Result<std::vector<MatchingSymbolRow>> find_for_footprint_matching(
        const SymbolScope& scope = {});
    /// 导入关联核对只需身份与引用，避免载入每个符号的属性 JSON。
    struct FootprintReferenceRow {
        std::string id;
        std::string name;
        std::string footprint_ref;
    };
    util::Result<std::vector<FootprintReferenceRow>> find_footprint_references();
    /// 空库没有分组行；调用方按 0 处理，不为计数读取完整符号。
    util::Result<std::unordered_map<std::string, int>> count_by_library() const;
    util::Result<std::vector<core::Symbol>> search(const std::string& keyword,
                                                 const core::Uuid& library_id = "");
    /// 引用某个元件类型 ID 的符号数（删除类型前的引用检查）。
    /// 查询失败返回错误 —— 绝不能当成 0 引用放行删除。
    util::Result<int> count_by_component_type(const std::string& type_id) const;
    int count() const;
    util::Result<int> count_checked() const;

private:
    core::Symbol row_to_symbol(sqlite3_stmt* stmt) const;
    bool bind_symbol_params(sqlite3_stmt* stmt, const core::Symbol& sym,
                            const std::string& properties_json) const;
    sqlite3* db_;
    DbSession* session_{nullptr};
    detail::ReusableStmt insert_stmt_;
    detail::ReusableStmt update_stmt_;
};

// ============================================================
// FootprintRepository — CRUD for footprints
// ============================================================
/// @brief CRUD repository for footprints.
class FootprintRepository {
public:
    explicit FootprintRepository(DbSession& session) : db_(session.handle()), session_(&session) {}
    explicit FootprintRepository(const DbSession& session) : db_(session.handle()) {}
    explicit FootprintRepository(const ReadSnapshot& snapshot) : db_(snapshot.handle()) {}

    util::Result<core::Footprint> insert(const core::Footprint& fp);
    util::Result<void> update(const core::Footprint& fp);
    util::Result<void> remove(const core::Uuid& id);
    util::Result<core::Footprint> find_by_id(const core::Uuid& id);
    util::Result<core::Footprint> find_by_name(const std::string& name);
    /// 按来源规范路径定位（同名不同 .pretty 目录的封装靠它区分）
    util::Result<core::Footprint> find_by_source_key(const std::string& source_key);
    /// @brief 旧协议回退：只给了 (库名, 封装名) 时唯一定位。
    ///
    /// 名字是显示字段、不是身份 —— 0 项 NotFound，多项 ambiguous
    /// （ValidationError），绝不静默取第一个。library 为空时按名字全局匹配，
    /// 同样要求唯一。
    util::Result<core::Footprint> resolve_legacy_reference(const std::string& library,
                                                           const std::string& name);
    util::Result<std::vector<core::Footprint>> find_all();
    /// 存在性判定只读身份/来源/引用名，跳过描述、属性 JSON 与焊盘定义。
    util::Result<std::vector<core::Footprint>> find_all_for_index();
    /// 自动匹配候选：只读判分所需字段，并在 SQL 层截断。
    /// limit == 0 表示不截断；排序与 find_all 一致（name）。
    util::Result<std::vector<core::Footprint>> find_for_matching(size_t limit);
    util::Result<std::vector<core::Footprint>> search(const std::string& keyword);
    /// 查询失败返回错误 —— 绝不能当成 0 引用放行删除。
    int count() const;
    util::Result<int> count_checked() const;

private:
    core::Footprint row_to_footprint(sqlite3_stmt* stmt) const;
    sqlite3* db_;
    DbSession* session_{nullptr};
    detail::ReusableStmt insert_stmt_;
    detail::ReusableStmt update_stmt_;
};

// ============================================================
// Model3DRepository — CRUD for 3D models
// ============================================================
/// @brief CRUD repository for 3D models.
class Model3DRepository {
public:
    explicit Model3DRepository(DbSession& session) : db_(session.handle()), session_(&session) {}
    explicit Model3DRepository(const DbSession& session) : db_(session.handle()) {}
    explicit Model3DRepository(const ReadSnapshot& snapshot) : db_(snapshot.handle()) {}

    util::Result<core::Model3D> insert(const core::Model3D& m);
    util::Result<void> update(const core::Model3D& m);
    util::Result<void> remove(const core::Uuid& id);
    util::Result<core::Model3D> find_by_id(const core::Uuid& id);
    util::Result<core::Model3D> find_by_path(const std::string& path);
    util::Result<std::vector<core::Model3D>> find_all();
    /// 存在性判定只需要 id + 文件路径。
    util::Result<std::vector<core::Model3D>> find_all_for_index();
    util::Result<std::vector<core::Model3D>> find_orphans();
    util::Result<int> count_checked() const;
    int count() const;

private:
    core::Model3D row_to_model(sqlite3_stmt* stmt) const;
    sqlite3* db_;
    DbSession* session_{nullptr};
    detail::ReusableStmt insert_stmt_;
    detail::ReusableStmt update_stmt_;
};

// ============================================================
// RelationshipRepository — symbol↔footprint↔3D links
// ============================================================
/// @brief Repository for symbol ↔ footprint ↔ 3D-model links.
class RelationshipRepository {
public:
    explicit RelationshipRepository(DbSession& session) : db_(session.handle()), session_(&session) {}
    explicit RelationshipRepository(const DbSession& session) : db_(session.handle()) {}
    explicit RelationshipRepository(const ReadSnapshot& snapshot) : db_(snapshot.handle()) {}

    // Symbol ↔ Footprint
    util::Result<void> link_symbol_to_footprint(
        const core::Uuid& sym_id, const core::Uuid& fp_id,
        const std::string& link_type = "explicit", double confidence = 1.0);
    util::Result<void> unlink_symbol_footprint(const core::Uuid& sym_id,
                                                const core::Uuid& fp_id);
    util::Result<std::optional<core::Uuid>> find_footprint_for_symbol(
        const core::Uuid& sym_id);
    util::Result<std::vector<core::Uuid>> find_symbols_for_footprint(
        const core::Uuid& fp_id);

    // Footprint ↔ 3D Model
    util::Result<void> link_footprint_to_model(
        const core::Uuid& fp_id, const core::Uuid& model_id,
        const std::string& link_type = "explicit");
    util::Result<void> unlink_footprint_model(const core::Uuid& fp_id,
                                               const core::Uuid& model_id);
    util::Result<std::vector<core::Uuid>> find_models_for_footprint(
        const core::Uuid& fp_id);

    // 关系表的一行 —— 同一符号可能挂多条关联，用单值 map 读会丢行
    struct SymbolLinkRow
    {
        std::string symbol_id;
        std::string footprint_id;
        std::string link_type;
        double confidence = 1.0;
    };

    // Bulk: all existing symbol→footprint links in one query (symbol_id → footprint_id)
    util::Result<std::unordered_map<std::string, std::string>> find_all_symbol_links();

    // Bulk: 逐行读出全部 symbol→footprint 关联（含关联类型），不合并多行
    util::Result<std::vector<SymbolLinkRow>> find_all_symbol_link_rows();

    // 单个符号的全部关联行：no-op/替换判断必须看完整集合，不能只看首条
    util::Result<std::vector<SymbolLinkRow>> find_symbol_link_rows(const core::Uuid& sym_id);

    // 删除某个符号的全部封装关联（重算关联前的一步）
    util::Result<void> unlink_all_symbol_footprints(const core::Uuid& sym_id);

    // Bulk: all footprint→model links (footprint_id → model ids)，避免按行点查
    util::Result<std::unordered_map<std::string, std::vector<std::string>>>
    find_all_model_links();

    // Bulk queries
    util::Result<std::vector<core::Uuid>> find_symbols_without_footprints();
    util::Result<std::vector<core::Uuid>> find_footprints_without_symbols();
    util::Result<std::vector<core::Uuid>> find_footprints_without_3d_models();
    util::Result<std::vector<core::Uuid>> find_orphan_models();

private:
    sqlite3* db_;
    DbSession* session_{nullptr};
    detail::ReusableStmt link_sym_fp_stmt_;
    detail::ReusableStmt unlink_sym_fp_stmt_;
    detail::ReusableStmt link_fp_model_stmt_;
    detail::ReusableStmt unlink_fp_model_stmt_;
    detail::ReusableStmt find_models_for_fp_stmt_;
};

// ============================================================
// 元件库仓库 — 符号+封装+3D 路径的组合
// ============================================================
/// @brief Repository for component libraries (symbol + footprint + 3D roots).
class ComponentLibraryRepository {
public:
    explicit ComponentLibraryRepository(DbSession& session) : db_(session.handle()), session_(&session) {}
    explicit ComponentLibraryRepository(const DbSession& session) : db_(session.handle()) {}
    explicit ComponentLibraryRepository(const ReadSnapshot& snapshot) : db_(snapshot.handle()) {}

    struct ComponentLibrary {
        std::string id;
        std::string name;
        std::string symbol_path;
        std::string footprint_path;
        std::string model_3d_path;
        bool enabled{true};
        int sort_order{0};
        bool locked{false};        ///< User-set lock — prevents delete/modify.
        bool is_protected{false};  ///< Official KiCad lib — cannot be unlocked.
    };

    util::Result<ComponentLibrary> insert(const ComponentLibrary& lib);
    util::Result<void> update(const ComponentLibrary& lib);
    util::Result<void> remove(const std::string& id);
    util::Result<std::vector<ComponentLibrary>> find_all();
    util::Result<std::vector<ComponentLibrary>> find_enabled();
    int count() const;

private:
    ComponentLibrary row_to_library(sqlite3_stmt* stmt) const;
    sqlite3* db_;
    DbSession* session_{nullptr};
};

// ============================================================
// ImportedFilesRepository — per-file mtime for incremental import
// ============================================================
/// @brief Repository for per-file mtimes used by incremental import.
class ImportedFilesRepository {
public:
    explicit ImportedFilesRepository(DbSession& session) : db_(session.handle()), session_(&session) {}
    explicit ImportedFilesRepository(const DbSession& session) : db_(session.handle()) {}
    explicit ImportedFilesRepository(const ReadSnapshot& snapshot) : db_(snapshot.handle()) {}

    // Returns the stored mtime (seconds since epoch) if the file was imported before
    util::Result<std::optional<int64_t>> find_mtime(const std::string& path);
    util::Result<void> upsert(const std::string& path, int64_t mtime);
    // Load all snapshots in one query — used to build an in-memory index
    util::Result<std::unordered_map<std::string, int64_t>> all();

private:
    sqlite3* db_;
    DbSession* session_{nullptr};
    detail::ReusableStmt upsert_stmt_;
};

}  // namespace kforge::storage
