#include "core/io/source_mutation.h"

#include "core/db/database.h"
#include "core/db/db_session.h"
#include "core/db/source_key.h"
#include "core/repo/repositories.h"
#define XXH_INLINE_ALL  // 与 symbol.cpp 同一用法：头文件内联实现，不额外加链接单元
#include "third_party/xxhash.h"
#include "util/logger.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <sqlite3.h>
#include <sstream>
#include <sys/stat.h>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace kforge::io
{

namespace fs = std::filesystem;

namespace
{

// ---- 进程内文件锁：按规范路径共享同一把锁，取锁顺序固定（小 → 大） ----

std::mutex g_registry_mutex;
std::atomic<std::uint64_t> g_source_lock_contentions{0};
std::map<std::string, std::weak_ptr<std::mutex>>& lock_registry()
{
    static std::map<std::string, std::weak_ptr<std::mutex>> registry;
    return registry;
}

/// 变更日志 id 在文件锁之外生成（并发路径各有各的锁）：随机引擎必须在
/// 每个线程各自一份，共享 static 会在引擎内部状态上数据竞争。
std::string make_operation_id()
{
    thread_local std::mt19937_64 gen(std::random_device{}());
    thread_local std::uniform_int_distribution<int> dist(0, 15);
    static const char hex[] = "0123456789abcdef";
    std::string id;
    id.reserve(16);
    for (int i = 0; i < 16; ++i)
        id += hex[dist(gen)];
    return id;
}

bool read_file(const fs::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return in.good() || in.eof();
}

/// 同目录唯一临时文件；调用方负责清理
bool write_temp(const fs::path& temp, const std::string& content, std::string& error)
{
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out)
    {
        error = "cannot create temp file: " + storage::path_to_utf8(temp);
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out)
    {
        error = "cannot write temp file: " + storage::path_to_utf8(temp);
        return false;
    }
    return true;
}

/// 平台替换：Windows 走 ReplaceFileW（保留属性、可带备份），其余回落到同卷改名
bool replace_target(const fs::path& target, const fs::path& replacement, std::string& error)
{
#ifdef _WIN32
    if (ReplaceFileW(target.wstring().c_str(), replacement.wstring().c_str(), nullptr,
                     REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr))
    {
        return true;
    }
    // 目标不存在或 ReplaceFileW 不支持该卷时回落到改名
#endif
    std::error_code ec;
    fs::rename(replacement, target, ec);
    if (ec)
    {
        error = "replace failed: " + storage::path_to_utf8(target) + ": error " +
                std::to_string(ec.value());
        return false;
    }
    return true;
}

/// 新建目标必须在发布瞬间仍然不存在；预检与发布之间可能有其他进程抢占。
/// 任意目录项已占位都整体失败，绝不回退到会覆盖目标的 replace/rename。
bool publish_new_target(const fs::path& target, const fs::path& replacement, std::string& error)
{
    std::string reason;
#ifdef _WIN32
    if (MoveFileW(replacement.c_str(), target.c_str()))
        return true;  // MoveFileW 不带替换标志，已有目标会原子拒绝。
    // system_category().message() 在中文 Windows/MinGW 可能返回 CP936，
    // 不能直接拼进 UTF-8 JSON 错误；稳定文本与数字码仍能准确定位失败。
    reason = "Windows error " + std::to_string(GetLastError());
#else
    // 临时文件与目标在同一目录：标准库硬链接以单次文件系统操作排他发布。
    // 成功后临时名字交给现有统一清理；清理失败不能把已发布项当成未发布。
    std::error_code ec;
    fs::create_hard_link(replacement, target, ec);
    if (!ec)
        return true;
    reason = ec.message();
#endif
    error = "cannot publish new source without replacing an existing target: " +
            storage::path_to_utf8(target) + ": " + reason;
    return false;
}

struct PlannedFile
{
    fs::path path;
    std::string key;      // 规范路径
    fs::path temp;
    fs::path backup;
    bool existed = false;
    bool remove = false;
    std::string old_digest;
    std::string new_digest;
};

std::string plan_to_json(const std::string& operation, const std::vector<PlannedFile>& files)
{
    nlohmann::json array = nlohmann::json::array();
    for (const auto& file : files)
    {
        nlohmann::json item;
        item["path"] = storage::path_to_utf8(file.path);
        item["temp"] = storage::path_to_utf8(file.temp);
        item["backup"] = storage::path_to_utf8(file.backup);
        item["existed"] = file.existed;
        item["remove"] = file.remove;
        item["old_digest"] = file.old_digest;
        item["new_digest"] = file.new_digest;
        array.push_back(std::move(item));
    }
    nlohmann::json root;
    root["operation"] = operation;
    root["files"] = std::move(array);
    return root.dump();
}

void remove_quietly(const fs::path& path)
{
    std::error_code ec;
    fs::remove(path, ec);
}

enum class Probe { Missing, Ok, Unreadable };

Probe probe_file(const fs::path& path, std::string& out)
{
    std::error_code ec;
    const auto entry = fs::symlink_status(path, ec);
    if (entry.type() == fs::file_type::not_found) return Probe::Missing;
    if (ec || !fs::is_regular_file(path, ec) || ec || !read_file(path, out))
        return Probe::Unreadable;
    return Probe::Ok;
}

/// 复用 write_temp / replace_target / publish_new_target 从已校验备份安全还原目标：
/// - 严禁直接 copy_file 覆盖目标；
/// - 动手前再次核对备份与目标状态，旧内容已在则跳过；
/// - 恢复被删除目标时用 publish_new_target 排他新建，不覆盖外部抢建内容。
bool restore_from_backup_safely(const fs::path& target, const fs::path& backup,
                                const std::string& expected_old_digest, bool target_was_removed,
                                const std::string& expected_new_digest, const std::string& op_id,
                                bool& skipped_already_intact, std::string& error)
{
    skipped_already_intact = false;

    std::string current_bytes;
    const Probe current_state = probe_file(target, current_bytes);
    if (current_state == Probe::Unreadable)
    {
        error = "cannot inspect target before restore: " + storage::path_to_utf8(target);
        return false;
    }
    if (current_state == Probe::Ok && content_digest(current_bytes) == expected_old_digest)
    {
        skipped_already_intact = true;
        return true;
    }

    if (target_was_removed)
    {
        if (current_state != Probe::Missing)
        {
            error = storage::path_to_utf8(target) + " was rebuilt externally before restore";
            return false;
        }
    }
    else
    {
        if (current_state != Probe::Ok ||
            (!expected_new_digest.empty() && content_digest(current_bytes) != expected_new_digest))
        {
            error = storage::path_to_utf8(target) + " changed externally before restore";
            return false;
        }
    }

    std::string backup_bytes;
    if (probe_file(backup, backup_bytes) != Probe::Ok ||
        content_digest(backup_bytes) != expected_old_digest)
    {
        error = "cannot restore " + storage::path_to_utf8(target) + ": backup missing or digest mismatch";
        return false;
    }

    fs::path restore_temp = target;
    restore_temp += "." + op_id + ".restore." + make_operation_id() + ".tmp";
    if (!write_temp(restore_temp, backup_bytes, error))
    {
        remove_quietly(restore_temp);
        return false;
    }

    const bool ok = target_was_removed ? publish_new_target(target, restore_temp, error)
                                       : replace_target(target, restore_temp, error);
    // 失败时清理未发布的临时文件；POSIX 硬链接成功后同样移除额外临时名字
    remove_quietly(restore_temp);
    if (!ok)
        return false;

    std::string verified;
    if (probe_file(target, verified) != Probe::Ok || content_digest(verified) != expected_old_digest)
    {
        error = "post-restore verification failed for " + storage::path_to_utf8(target);
        return false;
    }
    return true;
}

std::string cleanup_artifact(const fs::path& path)
{
    std::error_code ec;
    const auto entry = fs::symlink_status(path, ec);
    if (entry.type() == fs::file_type::not_found) return {};
    if (ec)
        return "cannot inspect " + storage::path_to_utf8(path) + ": error " +
               std::to_string(ec.value());
    if (!fs::is_regular_file(entry))
        return "not a temporary file: " + storage::path_to_utf8(path);
    fs::remove(path, ec);
    return ec ? "cannot remove " + storage::path_to_utf8(path) + ": error " +
                    std::to_string(ec.value())
              : std::string{};
}

std::string clear_mutation_in_txn(storage::DbSession& session, const std::string& id,
                                  const std::string& state)
{
    if (auto begun = session.begin(); !begun)
        return begun.error().format_message();
    auto* db = session.handle();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM file_mutations WHERE id=?1 AND state=?2",
                           -1, &stmt, nullptr) != SQLITE_OK)
    {
        std::string err = sqlite3_errmsg(db);
        (void) session.rollback();
        return err;
    }
    const bool bound = sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
                       sqlite3_bind_text(stmt, 2, state.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
    const int rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
    std::string error;
    if (rc != SQLITE_DONE)
        error = sqlite3_errmsg(db);
    else if (sqlite3_changes(db) != 1)
        error = "mutation state changed during finalization";
    sqlite3_finalize(stmt);
    if (!error.empty())
    {
        (void) session.rollback();
        return error;
    }
    if (auto committed = session.commit(); !committed)
        return committed.error().format_message();
    return {};
}

std::string clear_mutation_in_recovery(storage::DbSession& session, const std::string& id,
                                       const std::string& state)
{
    auto* db = session.handle();
    if (!db || sqlite3_get_autocommit(db) == 0)
        return "connection is not in autocommit state for recovery finalization";
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK)
        return sqlite3_errmsg(db);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM file_mutations WHERE id=?1 AND state=?2",
                           -1, &stmt, nullptr) != SQLITE_OK)
    {
        std::string err = sqlite3_errmsg(db);
        (void) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return err;
    }
    const bool bound = sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
                       sqlite3_bind_text(stmt, 2, state.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
    const int rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
    std::string error;
    if (rc != SQLITE_DONE)
        error = sqlite3_errmsg(db);
    else if (sqlite3_changes(db) != 1)
        error = "mutation state changed during finalization";
    sqlite3_finalize(stmt);
    if (!error.empty())
    {
        (void) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return error;
    }
    if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK)
    {
        std::string err = sqlite3_errmsg(db);
        if (sqlite3_get_autocommit(db) == 0)
            (void) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return err;
    }
    return {};
}

/// 候选文件的结构自检：括号深度不能变负、收尾必须归零（跳过字符串与转义）。
/// 只对 KiCad S-expression 文件生效 —— 写坏源文件比写不进去严重得多。
bool structurally_sane(const fs::path& path, const std::string& text)
{
    auto extension = storage::path_to_utf8(path.extension());
    if (extension.rfind(".kicad", 0) != 0)
        return true;
    int depth = 0;
    bool in_string = false;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        char c = text[i];
        if (in_string)
        {
            if (c == '\\')
            {
                ++i;
            }
            else if (c == '"')
            {
                in_string = false;
            }
            continue;
        }
        if (c == '"')
            in_string = true;
        else if (c == '(')
            ++depth;
        else if (c == ')')
        {
            --depth;
            if (depth < 0)
                return false;
        }
    }
    return depth == 0 && !in_string;
}

/// 根路径列表非空即算「配置了 root」
bool has_root(const std::string& root)
{
    return !root.empty();
}

/// 源文件的种类：决定它该落在组件库的哪一个 root 下 ——
/// 符号进符号 root、封装进封装 root、3D 模型进模型 root，三者不能互相顶替。
enum class SourceKind
{
    Symbol,
    Footprint,
    Model,
    Unknown,
};

SourceKind source_kind_of(const fs::path& path)
{
    std::string extension = storage::path_to_utf8(path.extension());
    for (char& c : extension)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (extension == ".kicad_sym")
        return SourceKind::Symbol;
    if (extension == ".kicad_mod")
        return SourceKind::Footprint;
    if (extension == ".step" || extension == ".stp" || extension == ".wrl" || extension == ".iges")
        return SourceKind::Model;
    return SourceKind::Unknown;
}

const char* source_kind_name(SourceKind kind)
{
    switch (kind)
    {
    case SourceKind::Symbol: return "symbol";
    case SourceKind::Footprint: return "footprint";
    case SourceKind::Model: return "3d-model";
    default: return "unknown";
    }
}

/// 该种类对应的 root（种类不明时没有对应 root）
const std::string& root_for_kind(
    const storage::ComponentLibraryRepository::ComponentLibrary& library, SourceKind kind)
{
    switch (kind)
    {
    case SourceKind::Symbol: return library.symbol_path;
    case SourceKind::Footprint: return library.footprint_path;
    case SourceKind::Model: return library.model_3d_path;
    default: break;
    }
    static const std::string empty;
    return empty;
}

/// 按 id 取组件库行；查询失败按错误上报，不当作「没有这个库」
util::Result<std::optional<storage::ComponentLibraryRepository::ComponentLibrary>>
find_component_library(const storage::DbSession& session, const std::string& id)
{
    auto libraries = storage::ComponentLibraryRepository(session).find_all();
    if (!libraries)
        return std::unexpected(libraries.error());
    for (const auto& library : *libraries)
        if (library.id == id)
            return std::optional<storage::ComponentLibraryRepository::ComponentLibrary>{library};
    return std::nullopt;
}

}  // namespace

SourcePathLockGuard acquire_source_path_locks(const std::vector<std::string>& keys)
{
    std::vector<std::string> sorted;
    sorted.reserve(keys.size());
    for (const auto& key : keys)
    {
        if (!key.empty())
            sorted.push_back(key);
    }
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

    SourcePathLockGuard guard;
    if (sorted.empty())
        return guard;

    guard.mutexes_.reserve(sorted.size());
    {
        // 只在建表/查找时持登记表锁；真正的等待在登记表之外做，
        // 避免一次慢操作把所有文件操作都堵在登记表上
        std::lock_guard registry_lock(g_registry_mutex);
        for (const auto& key : sorted)
        {
            auto& slot = lock_registry()[key];
            auto lock = slot.lock();
            if (!lock)
            {
                lock = std::make_shared<std::mutex>();
                slot = lock;
            }
            guard.mutexes_.push_back(std::move(lock));
        }
    }

    guard.locks_.reserve(guard.mutexes_.size());
    // 已按规范路径排序 → 全局取锁顺序一致，不会互相等待
    for (auto& mutex : guard.mutexes_)
    {
        std::unique_lock<std::mutex> lk(*mutex, std::defer_lock);
        if (!lk.try_lock())
        {
            g_source_lock_contentions.fetch_add(1, std::memory_order_release);
            lk.lock();
        }
        guard.locks_.push_back(std::move(lk));
    }
    return guard;
}

SourcePathLockGuard acquire_source_path_lock(const std::string& key)
{
    if (key.empty())
        return {};
    return acquire_source_path_locks(std::vector<std::string>{key});
}

std::uint64_t source_path_lock_contention_count() noexcept
{
    return g_source_lock_contentions.load(std::memory_order_acquire);
}

bool is_official_kicad_source(const fs::path& path)
{
    return storage::is_official_kicad_path(path);
}

util::Result<bool> source_write_blocked(const storage::DbSession& session, const fs::path& path,
                                        const std::string& owner)
{
    using Kind = util::Error::Kind;
    auto normalized_key = storage::source_key(path);
    if (normalized_key.empty())
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Cannot normalize source path: " + storage::path_to_utf8(path)));
    auto normalized = storage::path_from_utf8(normalized_key);
    if (is_official_kicad_source(normalized))
        return true;

    auto libraries = storage::ComponentLibraryRepository(session).find_all();
    if (!libraries)
        return std::unexpected(libraries.error());
    for (const auto& lib : *libraries)
    {
        if (!(lib.locked || lib.is_protected))
            continue;
        if ((!owner.empty() && lib.id == owner) ||
            storage::path_belongs_to(normalized, storage::path_from_utf8(lib.symbol_path)) ||
            storage::path_belongs_to(normalized, storage::path_from_utf8(lib.footprint_path)) ||
            storage::path_belongs_to(normalized, storage::path_from_utf8(lib.model_3d_path)))
            return true;
    }
    return false;
}

util::Result<void> authorize_source_write(const storage::DbSession& session, const fs::path& path,
                                          const std::string& owner)
{
    using Kind = util::Error::Kind;
    const std::string display_path = storage::path_to_utf8(path);
    auto blocked = source_write_blocked(session, path, owner);
    if (!blocked)
        return std::unexpected(blocked.error());
    if (*blocked)
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Source is locked, protected or lives in an official KiCad directory: " +
            display_path));

    auto key = storage::source_key(path);
    if (key.empty())
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Cannot normalize source path: " + display_path));

    const SourceKind kind = source_kind_of(path);
    if (kind == SourceKind::Unknown)
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Unsupported source file kind: " + display_path));

    // ---- 已登记来源：精确 source_key 命中之后还要核对真实归属 ----
    bool registered_library = false;
    std::string registered_owner;
    {
        storage::LibraryRepository libraries(session);
        auto row = libraries.find_by_source_key(key);
        if (row)
        {
            registered_library = true;
            registered_owner = row->component_library_id;
        }
        else if (row.error().kind() != Kind::NotFound)
        {
            return std::unexpected(row.error());  // 查询失败不能当允许
        }
        else if (kind == SourceKind::Symbol)
        {
            // 兼容旧库空来源键行（source_key IS NULL）：仅当唯一匹配该规范路径时认作已登记旧行，
            // 仍须走全部官方根/锁/归属核对；若多条旧行指向同一路径则报冲突拒绝。
            auto all_libs = libraries.find_all();
            if (!all_libs)
                return std::unexpected(all_libs.error());
            int legacy_matches = 0;
            std::string legacy_owner;
            for (const auto& candidate : *all_libs)
            {
                if (!candidate.source_key.empty() || candidate.file_path.empty())
                    continue;
                if (storage::source_key(candidate.file_path) == key)
                {
                    ++legacy_matches;
                    legacy_owner = candidate.component_library_id;
                }
            }
            if (legacy_matches > 1)
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Ambiguous legacy library rows share the same source path: " + display_path));
            if (legacy_matches == 1)
            {
                registered_library = true;
                registered_owner = std::move(legacy_owner);
            }
        }
    }
    bool registered_footprint = false;
    if (!registered_library)
    {
        storage::FootprintRepository footprints(session);
        auto row = footprints.find_by_source_key(key);
        if (row)
        {
            registered_footprint = true;
            // 封装的归属不在行上：由「哪个组件库的对应 root 真的包含它」判定
        }
        else if (row.error().kind() != Kind::NotFound)
        {
            return std::unexpected(row.error());
        }
    }

    if (registered_library)
    {
        if (!owner.empty())
        {
            auto claimed = find_component_library(session, owner);
            if (!claimed)
                return std::unexpected(claimed.error());
            if (!claimed->has_value())
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Caller owner no longer exists: " + display_path));
            if (!registered_owner.empty() && owner != registered_owner)
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Source is registered to another library: " + display_path));
            if (registered_owner.empty())
            {
                const std::string& claimed_root = root_for_kind(**claimed, kind);
                if (claimed_root.empty() ||
                    !storage::path_belongs_to(path, storage::path_from_utf8(claimed_root)))
                    return std::unexpected(util::Error::make<Kind::ValidationError>(
                        "Source is not claimed by the owning library: " + display_path));
            }
        }
        if (registered_owner.empty())
            return {};
        auto group = find_component_library(session, registered_owner);
        if (!group)
            return std::unexpected(group.error());
        if (!group->has_value())
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Registered owner no longer exists: " + display_path));
        const auto& library = **group;
        if (library.locked || library.is_protected)
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Source owner is locked or protected: " + display_path));
        const std::string& root = root_for_kind(library, kind);
        if (root.empty())
            return {};
        if (!storage::path_belongs_to(path, storage::path_from_utf8(root)))
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Registered source is outside its library " + std::string(source_kind_name(kind)) +
                " root: " + display_path));
        return {};
    }

    if (registered_footprint)
    {
        auto groups = storage::ComponentLibraryRepository(session).find_all();
        if (!groups)
            return std::unexpected(groups.error());
        std::vector<std::string> claimed;
        for (const auto& group : *groups)
        {
            if (!owner.empty() && group.id != owner)
                continue;
            const std::string& root = root_for_kind(group, kind);
            if (root.empty() || !storage::path_belongs_to(path, storage::path_from_utf8(root)))
                continue;
            if (group.locked || group.is_protected)
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Source root is locked or protected: " + display_path));
            claimed.push_back(group.id);
        }
        if (claimed.empty())
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                owner.empty() ? "Registered source is outside every writable library root: " +
                                    display_path
                              : "Source is not claimed by the owning library: " + display_path));
        if (owner.empty() && claimed.size() > 1)
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Source is claimed by several libraries and no owner was given: " + display_path));
        return {};
    }

    // ---- 未登记：必须落在明确登记的可写 root 之内，且 root 的种类与文件种类对应 ----
    auto libraries = storage::ComponentLibraryRepository(session).find_all();
    if (!libraries)
        return std::unexpected(libraries.error());
    std::vector<std::string> owners;
    bool any_root = false;
    for (const auto& lib : *libraries)
    {
        const std::string* roots[3] = {&lib.symbol_path, &lib.footprint_path, &lib.model_3d_path};
        for (const auto* root : roots)
            if (has_root(*root))
                any_root = true;
        const std::string& root = root_for_kind(lib, kind);
        if (!root.empty() && storage::path_belongs_to(path, storage::path_from_utf8(root)))
        {
            if (std::find(owners.begin(), owners.end(), lib.id) == owners.end())
                owners.push_back(lib.id);
        }
    }
    if (!any_root)
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "No writable library root is configured; refusing to write " + display_path));
    if (owners.empty())
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Source is not a registered writable source: " + display_path));
    if (!owner.empty())
    {
        if (std::find(owners.begin(), owners.end(), owner) == owners.end())
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Source is not claimed by the owning library: " + display_path));
        return {};
    }
    if (owners.size() > 1)
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Source is claimed by several libraries and no owner was given: " + display_path));
    return {};
}

static std::string format_digest(XXH64_hash_t hash)
{
    char buffer[17];
    snprintf(buffer, sizeof(buffer), "%016llX", static_cast<unsigned long long>(hash));
    return buffer;
}

std::string content_digest(const std::string& bytes)
{
    return format_digest(XXH64(bytes.data(), bytes.size(), 0));
}

util::Result<std::string> file_content_digest(const fs::path& path, std::uintmax_t expected_size)
{
    auto failed = [&]
    {
        return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
            "Cannot read complete import source: " + storage::path_to_utf8(path)));
    };
    // 目录在 POSIX/BSD 上也能被流成功打开：必须基于已打开的句柄确认常规文件，
    // 否则 expected_size == 0 的空读循环会把目录误当成 0 字节文件算出摘要。
#ifdef _WIN32
    std::FILE* file = ::_wfopen(path.c_str(), L"rb");
#else
    std::FILE* file = std::fopen(path.c_str(), "rb");
#endif
    if (!file)
        return failed();
    struct FileCloser
    {
        std::FILE* file;
        ~FileCloser()
        {
            if (file)
                std::fclose(file);
        }
    } closer{file};
#ifdef _WIN32
    struct _stat64 info
    {
    };
    const int descriptor = ::_fileno(file);
    if (descriptor < 0 || ::_fstat64(descriptor, &info) != 0 ||
        (info.st_mode & _S_IFMT) != _S_IFREG)
        return failed();
#else
    struct stat info
    {
    };
    const int descriptor = ::fileno(file);
    if (descriptor < 0 || ::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode))
        return failed();
#endif
    XXH64_state_t state;
    if (XXH64_reset(&state, 0) != XXH_OK)
        return failed();
    std::array<char, 64 * 1024> block;
    for (;;)
    {
        const std::size_t n = std::fread(block.data(), 1, block.size(), file);
        if (n > expected_size || XXH64_update(&state, block.data(), n) != XXH_OK)
            return failed();
        expected_size -= n;
        if (n < block.size())
        {
            if (std::ferror(file))
                return failed();
            break;
        }
    }
    if (expected_size != 0)
        return failed();
    return format_digest(XXH64_digest(&state));
}

util::Result<void> SourceMutationService::apply(
    const std::vector<FileChange>& changes,
    const std::function<util::Result<void>(storage::DbSession&)>& business,
    const std::function<util::Result<void>(const storage::DbSession&)>& preflight,
    const std::vector<std::string>& read_source_keys)
{
    using Kind = util::Error::Kind;
    if (changes.empty())
        return {};

    // ---- 1. 按规范路径排序取全部文件锁（RAII unique_lock，shared_ptr 活到解锁后）----
    std::vector<std::string> keys;
    keys.reserve(changes.size() + read_source_keys.size());
    for (const auto& change : changes)
    {
        auto key = storage::source_key(change.path);
        if (key.empty())
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Cannot normalize source path: " + storage::path_to_utf8(change.path)));
        keys.push_back(key);
    }
    for (const auto& dep_key : read_source_keys)
    {
        if (!dep_key.empty())
            keys.push_back(dep_key);
    }
    auto lock_guard = acquire_source_path_locks(keys);

    if (db_->writer_halted())
        return std::unexpected(util::Error::make<Kind::DbError>(
            "Database writer is halted: " + db_->writer_halt_reason()));

    const std::string operation = make_operation_id();
    std::vector<PlannedFile> planned;
    planned.reserve(changes.size());

    // ---- 2. 锁内复核：先执行业务 preflight，再核验来源路径身份、登记、保护、存在性与摘要 ----
    {
        auto session = db_->session();
        if (session.writer_halted())
            return std::unexpected(session.writer_halted_error());

        if (preflight)
        {
            if (auto checked = preflight(session); !checked)
                return checked;
        }

        for (std::size_t i = 0; i < changes.size(); ++i)
        {
            const auto& change = changes[i];
            if (storage::source_key(change.path) != keys[i])
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Source identity changed before mutation: " + storage::path_to_utf8(change.path)));
            const std::string display_path = storage::path_to_utf8(change.path);
            PlannedFile file;
            file.path = change.path;
            file.key = keys[i];
            file.remove = change.remove;
            file.temp = change.path;
            file.temp += "." + operation + ".tmp";
            file.backup = change.path;
            file.backup += "." + operation + ".bak";

            std::error_code ec;
            const fs::file_status entry = fs::symlink_status(change.path, ec);
            if (entry.type() == fs::file_type::not_found)
                ec.clear();
            if (ec)
                return std::unexpected(util::Error::make<Kind::IoError>(
                    "Cannot inspect source: " + display_path + ": error " +
                    std::to_string(ec.value())));
            const bool exists_any = entry.type() != fs::file_type::not_found;
            if (exists_any && change.expected_missing)
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Source appeared since it was read: " + display_path));

            file.existed = exists_any && fs::is_regular_file(change.path, ec) && !ec;
            if (ec)
                return std::unexpected(util::Error::make<Kind::IoError>(
                    "Cannot inspect source: " + display_path + ": error " +
                    std::to_string(ec.value())));

            if (file.existed)
            {
                std::string original;
                if (!read_file(change.path, original))
                    return std::unexpected(
                        util::Error::make<Kind::IoError>("Cannot read source: " + display_path));
                file.old_digest = content_digest(original);
                if (!change.expected_digest.empty() && change.expected_digest != file.old_digest)
                    return std::unexpected(util::Error::make<Kind::ValidationError>(
                        "Source changed since it was read: " + display_path));
            }
            else if (!change.allow_missing && !change.expected_missing)
            {
                return std::unexpected(
                    util::Error::make<Kind::NotFound>("Source missing: " + display_path));
            }

            if (auto allowed = authorize_source_write(session, change.path, change.owner); !allowed)
                return std::unexpected(allowed.error());

            planned.push_back(std::move(file));
        }
    }

    // ---- 3. 写临时文件与备份 ----
    auto cleanup_temp_backups = [&]
    {
        for (const auto& file : planned)
        {
            remove_quietly(file.temp);
            remove_quietly(file.backup);
        }
    };

    std::string error;
    for (std::size_t i = 0; i < planned.size(); ++i)
    {
        auto& file = planned[i];
        const std::string display_path = storage::path_to_utf8(file.path);
        if (!file.remove)
        {
            if (!file.existed)
            {
                std::error_code dir_ec;
                const fs::path parent = file.path.parent_path();
                if (!parent.empty())
                    fs::create_directories(parent, dir_ec);
            }
            if (!structurally_sane(file.path, changes[i].content))
            {
                cleanup_temp_backups();
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "candidate content is malformed: " + display_path));
            }
            if (!write_temp(file.temp, changes[i].content, error))
            {
                cleanup_temp_backups();
                return std::unexpected(util::Error::make<Kind::IoError>(error));
            }
            file.new_digest = content_digest(changes[i].content);
        }
        if (file.existed)
        {
            std::error_code ec;
            fs::copy_file(file.path, file.backup, fs::copy_options::overwrite_existing, ec);
            if (ec)
            {
                cleanup_temp_backups();
                return std::unexpected(util::Error::make<Kind::IoError>(
                    "Cannot back up source: " + display_path + ": error " +
                    std::to_string(ec.value())));
            }
            // 校验刚写入的备份摘要确实与已授权的 old_digest 一致
            std::string backup_bytes;
            if (probe_file(file.backup, backup_bytes) != Probe::Ok ||
                content_digest(backup_bytes) != file.old_digest)
            {
                cleanup_temp_backups();
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Source changed during backup creation: " + display_path));
            }
        }
    }

    // ---- 4. 序列化计划 + 短事务落 prepared 日志（确认落库后才替换文件）----
    std::string plan_payload;
    try
    {
        plan_payload = plan_to_json(operation, planned);
    }
    catch (const std::exception& e)
    {
        cleanup_temp_backups();
        return std::unexpected(util::Error::make<Kind::InternalError>(
            std::string("Cannot serialize source mutation plan: ") + e.what()));
    }
    catch (...)
    {
        cleanup_temp_backups();
        return std::unexpected(
            util::Error::make<Kind::InternalError>("Cannot serialize source mutation plan"));
    }

    {
        auto session = db_->session();
        if (auto begun = session.begin(); !begun)
        {
            cleanup_temp_backups();
            return std::unexpected(begun.error());
        }
        sqlite3_stmt* stmt = nullptr;
        auto* raw_db = session.handle();
        const char* sql = "INSERT INTO file_mutations(id,state,plan_json) VALUES(?1,'prepared',?2)";
        if (sqlite3_prepare_v2(raw_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        {
            const int ext = sqlite3_extended_errcode(raw_db);
            std::string msg = sqlite3_errmsg(raw_db);
            (void) session.rollback();
            cleanup_temp_backups();
            return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                "Cannot prepare mutation log: " + msg, ext));
        }
        const bool bound =
            sqlite3_bind_text(stmt, 1, operation.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
            sqlite3_bind_text(stmt, 2, plan_payload.c_str(),
                              static_cast<int>(plan_payload.size()), SQLITE_TRANSIENT) == SQLITE_OK;
        const int step_rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
        const int changed = (bound && step_rc == SQLITE_DONE) ? sqlite3_changes(raw_db) : 0;
        const bool inserted = bound && step_rc == SQLITE_DONE && changed == 1;
        const int insert_ext = inserted ? SQLITE_OK : sqlite3_extended_errcode(raw_db);
        const std::string insert_err =
            inserted ? std::string{}
                     : (bound && step_rc == SQLITE_DONE
                            ? ("affected " + std::to_string(changed) + " rows (expected 1)")
                            : std::string(sqlite3_errmsg(raw_db)));
        sqlite3_finalize(stmt);
        if (!inserted)
        {
            (void) session.rollback();
            cleanup_temp_backups();
            return std::unexpected(util::Error::make_with_sqlite_code<Kind::DbError>(
                "Cannot write mutation log: " + insert_err, insert_ext));
        }
        if (auto committed = session.commit(); !committed)
        {
            // 若 prepared 提交结果未知（uncertain）：严禁清理 temp/backup，原样保留供重开恢复！
            if (!committed.error().uncertain())
                cleanup_temp_backups();
            return std::unexpected(committed.error());
        }
    }

    // ---- 5. 替换目标文件（不持数据库写锁）：提前 reserve + 异常守卫保证已发布项必定进入统一收尾 ----
    std::vector<PlannedFile*> replaced;
    replaced.reserve(planned.size());

    // ---- 统一回滚收尾：不持 DB 写锁执行安全还原，整组核验后才清 temp/backup/log；
    //      无法安全收尾时在放开文件锁前暂停后续写入，保留现场证据。 ----
    auto finish_rollback_unlocked = [&]() noexcept
    {
        try
        {
            std::string rollback_failure;
            for (auto it = replaced.rbegin(); it != replaced.rend(); ++it)
            {
                auto* file = *it;
                if (file->existed)
                {
                    bool skipped = false;
                    std::string step_err;
                    if (!restore_from_backup_safely(file->path, file->backup, file->old_digest,
                                                    file->remove, file->new_digest, operation,
                                                    skipped, step_err))
                    {
                        rollback_failure = step_err;
                        kforge::util::log_error{}("Restore failed for {}: {}",
                                                  storage::path_to_utf8(file->path), step_err);
                        break;
                    }
                }
                else
                {
                    // 新建项仅在摘要仍匹配本次发布内容时才删除
                    std::string current_bytes;
                    const Probe state = probe_file(file->path, current_bytes);
                    if (state == Probe::Missing)
                        continue;
                    if (state == Probe::Ok && content_digest(current_bytes) == file->new_digest)
                    {
                        std::error_code ec;
                        fs::remove(file->path, ec);
                        if (ec)
                        {
                            rollback_failure = "cannot remove newly created file " +
                                               storage::path_to_utf8(file->path) + ": error " +
                                               std::to_string(ec.value());
                            break;
                        }
                    }
                    else
                    {
                        rollback_failure = storage::path_to_utf8(file->path) +
                                           " changed externally before rollback delete";
                        break;
                    }
                }
            }

            // 整组核验：确认所有已发布项均回到操作前状态，未发布项保持原样
            if (rollback_failure.empty())
            {
                for (const auto* file : replaced)
                {
                    std::string verified;
                    const Probe state = probe_file(file->path, verified);
                    const bool ok = file->existed
                                        ? (state == Probe::Ok &&
                                           content_digest(verified) == file->old_digest)
                                        : (state == Probe::Missing);
                    if (!ok)
                    {
                        rollback_failure = "rollback verification failed for " +
                                           storage::path_to_utf8(file->path);
                        break;
                    }
                }
            }

            if (rollback_failure.empty())
            {
                for (const auto& file : planned)
                {
                    rollback_failure = cleanup_artifact(file.temp);
                    if (rollback_failure.empty())
                        rollback_failure = cleanup_artifact(file.backup);
                    if (!rollback_failure.empty())
                        break;
                }
            }

            if (rollback_failure.empty())
            {
                auto session = db_->session();
                rollback_failure = clear_mutation_in_txn(session, operation, "prepared");
            }

            if (!rollback_failure.empty())
            {
                kforge::util::log_error{}(
                    "Source mutation {} rollback finalization incomplete: {}", operation,
                    rollback_failure);
                // 在放开文件锁之前暂停后续写入，防止残留未清时继续改写
                db_->halt_writer("Source mutation " + operation + " rollback incomplete: " +
                                 rollback_failure);
            }
        }
        catch (const std::exception& e)
        {
            db_->halt_writer("Source mutation " + operation + " rollback threw exception: " +
                             e.what());
        }
        catch (...)
        {
            db_->halt_writer("Source mutation " + operation + " rollback threw unknown exception");
        }
    };

    struct RollbackGuard
    {
        decltype(finish_rollback_unlocked)& fn;
        bool armed = true;
        void disarm() noexcept { armed = false; }
        ~RollbackGuard() noexcept
        {
            if (armed)
                fn();
        }
    } rollback_guard{finish_rollback_unlocked, true};

    // 发布前逐项复核目标文件与备份/临时文件，杜绝跨越 prepared 期间被外部改写后静默覆盖或删除
    auto verify_before_publish = [](const PlannedFile& file, std::string& out_error) -> bool
    {
        const std::string display = storage::path_to_utf8(file.path);
        std::string current_bytes;
        const Probe target_state = probe_file(file.path, current_bytes);
        if (file.existed)
        {
            if (target_state != Probe::Ok || content_digest(current_bytes) != file.old_digest ||
                storage::existing_source_key(file.path) != file.key)
            {
                out_error = "Source changed externally before publish: " + display;
                return false;
            }
            std::string backup_bytes;
            if (probe_file(file.backup, backup_bytes) != Probe::Ok ||
                content_digest(backup_bytes) != file.old_digest)
            {
                out_error = "Backup missing or digest mismatch before publish: " + display;
                return false;
            }
        }
        else
        {
            if (target_state != Probe::Missing)
            {
                out_error = "Source appeared externally before publish: " + display;
                return false;
            }
        }
        if (!file.remove)
        {
            std::string temp_bytes;
            if (probe_file(file.temp, temp_bytes) != Probe::Ok ||
                content_digest(temp_bytes) != file.new_digest)
            {
                out_error = "Staged temp file missing or digest mismatch before publish: " + display;
                return false;
            }
        }
        return true;
    };

    for (auto& file : planned)
    {
        if (!verify_before_publish(file, error))
            break;
        if (file.remove)
        {
            if (file.existed)
            {
                std::error_code ec;
                fs::remove(file.path, ec);
                if (ec)
                {
                    error = "delete failed: " + storage::path_to_utf8(file.path) + ": error " +
                            std::to_string(ec.value());
                    break;
                }
                replaced.push_back(&file);  // 已提前 reserve，不抛分配异常
            }
            continue;
        }
        const bool published = file.existed ? replace_target(file.path, file.temp, error)
                                            : publish_new_target(file.path, file.temp, error);
        if (!published)
            break;
        replaced.push_back(&file);  // 已提前 reserve，不抛分配异常
    }

    if (!error.empty())
    {
        rollback_guard.disarm();
        finish_rollback_unlocked();
        return std::unexpected(util::Error::make<Kind::IoError>(error));
    }

    // ---- 6. 业务事务 + 文件变化意图 + applied，同一事务提交 ----
    const bool has_file_effect = std::ranges::any_of(planned, [](const PlannedFile& file)
    {
        if (file.remove)
            return file.existed;
        return !file.existed || file.old_digest != file.new_digest;
    });

    std::optional<util::Error> tx_error;
    bool commit_uncertain = false;
    {
        auto session = db_->session();
        if (auto begun = session.begin(); !begun)
        {
            tx_error = begun.error();
        }
        else
        {
            if (has_file_effect)
            {
                if (auto marked_intent = session.mark_file_change_intent(); !marked_intent)
                    tx_error = marked_intent.error();
            }

            if (!tx_error)
            {
                util::Result<void> done;
                try
                {
                    done = business(session);
                }
                catch (const std::exception& e)
                {
                    done = std::unexpected(util::Error::make<Kind::InternalError>(
                        std::string("Business callback threw exception: ") + e.what()));
                }
                catch (...)
                {
                    done = std::unexpected(util::Error::make<Kind::InternalError>(
                        "Business callback threw unknown exception"));
                }
                if (!done)
                    tx_error = done.error();
            }

            if (!tx_error)
            {
                auto* db = session.handle();
                sqlite3_stmt* stmt = nullptr;
                const int prep_rc = sqlite3_prepare_v2(
                    db,
                    "UPDATE file_mutations SET state='applied' WHERE id=?1 AND state='prepared'",
                    -1, &stmt, nullptr);
                const bool bound =
                    prep_rc == SQLITE_OK &&
                    sqlite3_bind_text(stmt, 1, operation.c_str(), -1, SQLITE_TRANSIENT) ==
                        SQLITE_OK;
                const int step_rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
                const int changed = (bound && step_rc == SQLITE_DONE) ? sqlite3_changes(db) : 0;
                const bool marked = bound && step_rc == SQLITE_DONE && changed == 1;
                const int ext = marked ? SQLITE_OK : sqlite3_extended_errcode(db);
                const std::string failure =
                    marked ? std::string{}
                           : (bound && step_rc == SQLITE_DONE
                                  ? ("affected " + std::to_string(changed) + " rows (expected 1)")
                                  : std::string(sqlite3_errmsg(db)));
                sqlite3_finalize(stmt);
                if (!marked)
                {
                    tx_error = util::Error::make_with_sqlite_code<Kind::DbError>(
                        "Cannot mark source mutation applied: " + failure, ext);
                }
            }

            if (tx_error)
            {
                if (auto rolled = session.rollback(); !rolled && session.transaction_active())
                    session.halt_writer("ROLLBACK failed in SourceMutationService::apply: " +
                                        rolled.error().format_message());
            }
            else if (auto committed = session.commit(); !committed)
            {
                tx_error = committed.error();
                commit_uncertain = committed.error().uncertain();
            }
        }
    }  // 在任何文件补偿之前释放 DbSession，确保 DB 写锁不跨文件替换

    if (tx_error)
    {
        if (commit_uncertain)
        {
            // 提交结果未知：绝不盲目还原文件、绝不清日志/备份，保留现场并保持停写状态
            rollback_guard.disarm();
            kforge::util::log_error{}("Source mutation {} commit outcome uncertain: {}", operation,
                                      tx_error->format_message());
            return std::unexpected(*tx_error);
        }
        rollback_guard.disarm();
        finish_rollback_unlocked();
        return std::unexpected(*tx_error);
    }

    // 业务事务已确认提交：解除回滚守卫，进入提交后清理阶段
    rollback_guard.disarm();

    // ---- 7. 业务已确认提交：锁内整组核验后才清 temp/backup，最后按 ID 与状态清 applied 日志 ----
    for (const auto& file : planned)
    {
        std::string current;
        const auto state = probe_file(file.path, current);
        const bool verified =
            file.remove ? state == Probe::Missing
                        : (state == Probe::Ok && content_digest(current) == file.new_digest);
        if (!verified)
        {
            error = "cannot verify committed source " + storage::path_to_utf8(file.path);
            break;
        }
    }
    if (error.empty())
    {
        for (const auto& file : planned)
        {
            error = cleanup_artifact(file.temp);
            if (error.empty())
                error = cleanup_artifact(file.backup);
            if (!error.empty())
                break;
        }
    }
    if (error.empty())
    {
        auto session = db_->session();
        error = clear_mutation_in_txn(session, operation, "applied");
    }
    if (!error.empty())
    {
        kforge::util::log_warn{}("Source mutation {} committed, finalization pending: {}",
                                 operation, error);
        // 无法安全收尾时在放开文件锁前暂停后续写入，同时保留本次业务已提交的成功事实
        db_->halt_writer("Source mutation " + operation + " post-commit finalization pending: " +
                         error);
    }
    return {};
}

RecoveryReport SourceMutationService::recover()
{
    RecoveryReport report;
    auto conflict = [&](const std::string& id, const std::string& message)
    {
        report.conflicts++;
        report.messages.push_back("mutation " + id + ": " + message);
    };

    try
    {
        struct Row
        {
            std::string id;
            std::string state;
            std::string plan;
        };
        std::vector<Row> rows;
        {
            auto session = db_->session();
            sqlite3_stmt* stmt = nullptr;
            int read_rc = sqlite3_prepare_v2(
                session.handle(),
                "SELECT id, state, plan_json FROM file_mutations ORDER BY created_at", -1, &stmt,
                nullptr);
            if (read_rc == SQLITE_OK)
            {
                while ((read_rc = sqlite3_step(stmt)) == SQLITE_ROW)
                {
                    const auto* id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                    const auto* state = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
                    const auto* plan = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
                    rows.push_back({id ? id : "", state ? state : "", plan ? plan : ""});
                }
            }
            sqlite3_finalize(stmt);
            if (read_rc != SQLITE_DONE)
            {
                report.conflicts++;
                report.messages.push_back(
                    std::string("mutation log: cannot read pending changes: ") +
                    sqlite3_errmsg(session.handle()));
                kforge::util::log_error{}("Source recovery: {}", report.messages.back());
                return report;
            }
        }

        auto digest_well_formed = [](const std::string& digest)
        {
            if (digest.empty())
                return true;
            if (digest.size() != 16)
                return false;
            for (char c : digest)
            {
                if (!std::isxdigit(static_cast<unsigned char>(c)))
                    return false;
            }
            return true;
        };

        auto read_string_field = [](const nlohmann::json& entry, const char* key, std::string& out)
        {
            auto it = entry.find(key);
            if (it == entry.end() || !it->is_string())
                return false;
            out = it->get<std::string>();
            return true;
        };
        auto read_bool_field = [](const nlohmann::json& entry, const char* key, bool& out)
        {
            auto it = entry.find(key);
            if (it == entry.end() || !it->is_boolean())
                return false;
            out = it->get<bool>();
            return true;
        };

        struct Item
        {
            fs::path path;
            fs::path temp;
            fs::path backup;
            bool existed = false;
            bool remove = false;
            std::string old_digest;
            std::string new_digest;
        };

        for (const auto& row : rows)
        {
            if (!storage::is_valid_utf8(row.plan))
            {
                conflict(row.id, "plan_json is not valid UTF-8; cannot decode paths safely");
                continue;
            }
            nlohmann::json plan;
            try
            {
                plan = nlohmann::json::parse(row.plan);
            }
            catch (const std::exception& e)
            {
                conflict(row.id, std::string("unreadable plan (") + e.what() + ")");
                continue;
            }

            if (row.state != "prepared" && row.state != "applied")
            {
                conflict(row.id, "unknown state '" + row.state + "'");
                continue;
            }
            if (!plan.contains("files") || !plan["files"].is_array())
            {
                conflict(row.id, "plan has no file list");
                continue;
            }

            std::vector<Item> items;
            bool malformed = false;
            std::string decode_err;
            try
            {
                for (auto& entry : plan["files"])
                {
                    if (!entry.is_object())
                    {
                        malformed = true;
                        break;
                    }
                    Item item;
                    std::string path_str;
                    std::string temp_str;
                    std::string backup_str;
                    std::string old_digest;
                    std::string new_digest;
                    if (!read_string_field(entry, "path", path_str) ||
                        !read_string_field(entry, "temp", temp_str) ||
                        !read_string_field(entry, "backup", backup_str) ||
                        !read_bool_field(entry, "existed", item.existed) ||
                        !read_bool_field(entry, "remove", item.remove) ||
                        !read_string_field(entry, "old_digest", old_digest) ||
                        !read_string_field(entry, "new_digest", new_digest))
                    {
                        malformed = true;
                        break;
                    }
                    auto p = storage::try_path_from_utf8(path_str);
                    auto t = storage::try_path_from_utf8(temp_str);
                    auto b = storage::try_path_from_utf8(backup_str);
                    if (!p || !t || !b)
                    {
                        decode_err = "cannot safely decode UTF-8 path in mutation plan";
                        malformed = true;
                        break;
                    }
                    item.path = std::move(*p);
                    item.temp = std::move(*t);
                    item.backup = std::move(*b);
                    item.old_digest = std::move(old_digest);
                    item.new_digest = std::move(new_digest);
                    if (item.path.empty() || item.temp.empty() || item.backup.empty() ||
                        !digest_well_formed(item.old_digest) ||
                        !digest_well_formed(item.new_digest) ||
                        (item.existed && item.old_digest.empty()) ||
                        (!item.existed && !item.old_digest.empty()) ||
                        (!item.remove && item.new_digest.empty()) ||
                        (item.remove && !item.new_digest.empty()))
                    {
                        malformed = true;
                        break;
                    }
                    items.push_back(std::move(item));
                }
            }
            catch (const std::exception&)
            {
                malformed = true;
            }
            if (malformed || items.empty())
            {
                conflict(row.id,
                         decode_err.empty()
                             ? "malformed plan (missing, mistyped or self-contradictory file entry)"
                             : decode_err);
                continue;
            }

            // ---- 1. 整组预检：只看不动，任何一项冲突就整组保留 ----
            enum class Action
            {
                Noop,           // 目标已是应有状态，无需改动
                Restore,        // 用已验证的备份通过临时文件安全还原
                RemoveCreated,  // 删掉本次新建且摘要仍匹配的文件
            };
            struct Step
            {
                const Item* item = nullptr;
                Action action = Action::Noop;
            };
            std::vector<Step> steps;
            bool blocked = false;
            for (const auto& item : items)
            {
                const std::string display_path = storage::path_to_utf8(item.path);
                std::string current;
                Probe state = probe_file(item.path, current);
                std::string current_digest =
                    state == Probe::Ok ? content_digest(current) : std::string();
                if (state == Probe::Unreadable)
                {
                    conflict(row.id, "cannot read " + display_path);
                    blocked = true;
                    break;
                }

                if (row.state == "prepared")
                {
                    if (item.remove)
                    {
                        if (state == Probe::Missing)
                        {
                            std::string backup_bytes;
                            Probe backup_state = probe_file(item.backup, backup_bytes);
                            if (backup_state != Probe::Ok ||
                                content_digest(backup_bytes) != item.old_digest)
                            {
                                conflict(row.id, "cannot restore " + display_path +
                                                     ": no verified backup");
                                blocked = true;
                                break;
                            }
                            steps.push_back({&item, Action::Restore});
                        }
                        else if (current_digest == item.old_digest)
                        {
                            steps.push_back({&item, Action::Noop});
                        }
                        else
                        {
                            conflict(row.id, display_path + " was rebuilt externally; content kept");
                            blocked = true;
                            break;
                        }
                    }
                    else if (item.existed)
                    {
                        if (state == Probe::Ok && current_digest == item.new_digest)
                        {
                            std::string backup_bytes;
                            Probe backup_state = probe_file(item.backup, backup_bytes);
                            if (backup_state != Probe::Ok ||
                                content_digest(backup_bytes) != item.old_digest)
                            {
                                conflict(row.id, "cannot restore " + display_path +
                                                     ": no verified backup");
                                blocked = true;
                                break;
                            }
                            steps.push_back({&item, Action::Restore});
                        }
                        else if (state == Probe::Ok && current_digest == item.old_digest)
                        {
                            steps.push_back({&item, Action::Noop});
                        }
                        else
                        {
                            conflict(row.id, display_path + " was edited externally; content kept");
                            blocked = true;
                            break;
                        }
                    }
                    else
                    {
                        if (state == Probe::Missing)
                            steps.push_back({&item, Action::Noop});
                        else if (current_digest == item.new_digest)
                            steps.push_back({&item, Action::RemoveCreated});
                        else
                        {
                            conflict(row.id,
                                     display_path + " already exists with unknown content; kept");
                            blocked = true;
                            break;
                        }
                    }
                }
                else  // applied
                {
                    if (item.remove)
                    {
                        if (state != Probe::Missing)
                        {
                            conflict(row.id,
                                     display_path + " was rebuilt after the recorded delete; kept");
                            blocked = true;
                            break;
                        }
                        steps.push_back({&item, Action::Noop});
                    }
                    else
                    {
                        if (state != Probe::Ok)
                        {
                            conflict(row.id, display_path + " is missing but was recorded as applied");
                            blocked = true;
                            break;
                        }
                        if (current_digest != item.new_digest)
                        {
                            conflict(row.id,
                                     display_path + " differs from the recorded result; kept");
                            blocked = true;
                            break;
                        }
                        steps.push_back({&item, Action::Noop});
                    }
                }
            }
            if (blocked || steps.size() != items.size())
                continue;

            // ---- 2. 全部预检通过后逐项复核再动手（不直接覆盖复制到目标）----
            bool io_failed = false;
            for (const auto& step : steps)
            {
                if (step.action == Action::Restore)
                {
                    bool skipped = false;
                    std::string step_err;
                    if (!restore_from_backup_safely(step.item->path, step.item->backup,
                                                    step.item->old_digest, step.item->remove,
                                                    step.item->new_digest, row.id, skipped,
                                                    step_err))
                    {
                        conflict(row.id, step_err);
                        io_failed = true;
                        break;
                    }
                    if (!skipped)
                        report.restored++;
                }
                else if (step.action == Action::RemoveCreated)
                {
                    std::string current_bytes;
                    const Probe cur = probe_file(step.item->path, current_bytes);
                    if (cur == Probe::Missing)
                        continue;
                    if (cur != Probe::Ok || content_digest(current_bytes) != step.item->new_digest)
                    {
                        conflict(row.id, storage::path_to_utf8(step.item->path) +
                                             " changed externally before cleanup; kept");
                        io_failed = true;
                        break;
                    }
                    std::error_code ec;
                    fs::remove(step.item->path, ec);
                    if (ec)
                    {
                        conflict(row.id, "cannot remove half-written " +
                                             storage::path_to_utf8(step.item->path) + ": error " +
                                             std::to_string(ec.value()));
                        io_failed = true;
                        break;
                    }
                    report.restored++;
                }
            }
            if (io_failed)
                continue;

            // 整组核验成功后再清理临时产物与备份
            for (const auto& item : items)
            {
                auto err = cleanup_artifact(item.temp);
                if (err.empty())
                    err = cleanup_artifact(item.backup);
                if (!err.empty())
                {
                    conflict(row.id, err);
                    io_failed = true;
                    break;
                }
            }
            if (io_failed)
                continue;

            // 最后按 ID 和状态在显式事务中清日志（允许在清理停写状态下完成恢复收尾）
            {
                auto session = db_->session();
                if (const auto err = clear_mutation_in_recovery(session, row.id, row.state);
                    !err.empty())
                {
                    conflict(row.id, "cannot clear mutation log: " + err);
                    continue;
                }
            }
            if (row.state == "applied")
                report.finalized += static_cast<int>(items.size());
        }
    }
    catch (const std::exception& e)
    {
        report.conflicts++;
        report.messages.push_back(std::string("recovery exception: ") + e.what());
    }
    catch (...)
    {
        report.conflicts++;
        report.messages.push_back("recovery exception: unknown");
    }

    for (const auto& message : report.messages)
        kforge::util::log_error{}("Source recovery: {}", message);
    if (report.restored > 0 || report.finalized > 0 || report.conflicts > 0)
        kforge::util::log_info{}("Source recovery: {} restored, {} finalized, {} conflicts",
                                 report.restored, report.finalized, report.conflicts);
    return report;
}

}  // namespace kforge::io
