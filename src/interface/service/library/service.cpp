#include "interface/service/library/service.h"

#include "correspondence/checker.h"
#include "core/io/parser/footprint_parser.h"
#include "core/io/parser/symbol_lib_parser.h"
#include "interface/service/editing/history.h"
#include "interface/service/import/pipeline.h"
#include "core/io/sexpr/text_util.h"
#include "core/db/database.h"
#include "core/io/source_mutation.h"
#include "core/repo/repositories.h"
#include "util/logger.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace kforge::services {
using Kind = util::Error::Kind;

LibraryService::LibraryService(storage::Database* db, classifier::TypeMatchingStore* matching_store)
    : db_(db), matching_store_(matching_store ? matching_store : &classifier::TypeMatchingStore::instance()) {}

// -- Import bridges (delegate to ImportPipeline) --

namespace
{
using ImportResult = kforge::services::ImportPipeline::Result;

/// pipeline 的结果汇总成 ImportStats：errors 是完整事件计数，不是明细条数。
LibraryService::ImportStats stats_of(const ImportResult& result)
{
    LibraryService::ImportStats stats;
    stats.symbols = result.symbols;
    stats.footprints = result.footprints;
    stats.models_3d = result.models_3d;
    stats.skipped = result.skipped;
    // 完整计数（uint64）：101 个失败库就是 101，不受 100 条明细上限影响
    stats.errors = result.error_count;
    stats.warnings = result.warning_count;
    stats.failed_files = result.failed_files;
    stats.evaluation_limited = result.evaluation_limited;
    stats.evaluation_errors = result.evaluation_errors;
    // 明细合并：错误在前，合并后仍限 100 条；完整数量由 errors/warnings 承载
    stats.messages = result.errors;
    for (const auto& warning : result.warnings)
    {
        if (stats.messages.size() >= kMaxReportMessages)
            break;
        stats.messages.push_back(warning);
    }
    return stats;
}

/// 有限明细 + 完整数量：日志只展示保留下来的条目，并如实说明还有多少没打出
void log_report(const ImportResult& result, const char* prefix)
{
    for (const auto& message : result.errors)
        kforge::util::log_error{}("{} error: {}", prefix, message);
    for (const auto& warning : result.warnings)
        kforge::util::log_warn{}("{} warning: {}", prefix, warning);
    if (result.error_count > result.errors.size() || result.warning_count > result.warnings.size())
    {
        kforge::util::log_warn{}("{}: {} error(s) and {} warning(s) total; {} error and {} warning "
                                 "detail(s) kept",
                                 prefix, result.error_count, result.warning_count,
                                 result.errors.size(), result.warnings.size());
    }
}

/// 整数桥：错误必须在调用端可见（不能只抽计数）。返回前一律先发布保留的
/// 告警明细与完整数量 —— 有错误也不能吞掉已提交操作产生的告警。
util::Result<int> int_result(const ImportResult& result, int count)
{
    log_report(result, "import");
    if (!result.ok())
    {
        std::string message = result.errors.empty() ? std::string("import failed")
                                                    : result.errors.front();
        for (std::size_t i = 1; i < result.errors.size(); ++i)
            message += " | " + result.errors[i];
        if (result.error_count > result.errors.size())
            message += " | (+" + std::to_string(result.error_count - result.errors.size())
                       + " more error(s))";
        return std::unexpected(util::Error::make<Kind::ServiceError>(std::move(message)));
    }
    return count;
}
}  // namespace

util::Result<int> LibraryService::import_symbol_library(const std::filesystem::path& path,
                                                         const std::string& comp_lib_id) {
    auto r = ImportPipeline(*db_, nullptr, false, matching_store_)
        | symbols_from{path.string(), comp_lib_id}
        | execute;
    return int_result(r, r.symbols);
}

util::Result<int> LibraryService::import_footprint(const std::filesystem::path& path) {
    // footprints_from 只支持目录；单文件路径保持旧语义（不导入、不报错），
    // 但 pipeline 的健康失败与关联阶段的真实错误仍必须带出去。
    (void)path;
    auto r = ImportPipeline(*db_, nullptr, false, matching_store_).operator|(execute);
    return int_result(r, 0);
}

util::Result<LibraryService::ImportStats> LibraryService::import_directory(
    const std::filesystem::path& dir, const std::string& comp_lib_id) {
    auto r = ImportPipeline(*db_, nullptr, false, matching_store_)
        | symbols_from{dir.string(), comp_lib_id}
        | execute;
    auto stats = stats_of(r);
    if (!r.ok())
    {
        // 全局健康失败 / 没有任何已提交内容：这是操作级失败，不是「带错误的成功」
        if (r.symbols == 0 && r.footprints == 0 && r.models_3d == 0)
            return std::unexpected(util::Error::make<Kind::ServiceError>(
                stats.messages.empty() ? std::string("import failed") : stats.messages.front()));
    }
    log_report(r, "import");
    return stats;
}

util::Result<int> LibraryService::scan_3d_models(const std::filesystem::path& dir) {
    auto r = ImportPipeline(*db_, nullptr, false, matching_store_)
        | models_from{dir.string()}
        | execute;
    return int_result(r, r.models_3d);
}

// ============================================================
// delete_library
// ============================================================

util::Result<LibraryService::DeleteLibResult> LibraryService::delete_library(
    const core::Uuid& lib_id, bool delete_file) {
    if (lib_id.empty())
        return std::unexpected(util::Error::make<Kind::ValidationError>("Missing library id"));

    // 严格遵守统一锁序：editing_commit_mutex() → 来源路径锁 → 写会话。
    std::lock_guard<std::mutex> edit_lock(editing_commit_mutex());

    std::filesystem::path file_path;
    std::string source_key;
    std::string component_library_id;
    bool found = false;
    {
        auto borrowed = db_->borrow_writer();
        if (!borrowed)
            return std::unexpected(borrowed.error());
        auto& session = *borrowed;
        auto libs = storage::LibraryRepository(session).find_all();
        if (!libs)
            return std::unexpected(libs.error());
        for (const auto& l : *libs)
        {
            if (l.id == lib_id)
            {
                file_path = l.file_path;
                source_key = l.source_key;
                component_library_id = l.component_library_id;
                found = true;
                break;
            }
        }
        if (!found)
            return std::unexpected(
                util::Error::make<Kind::NotFound>("Library not found: " + lib_id));

        // 统一保护判定：归属组件库锁/保护，或文件位于官方/锁定/保护根内均拒绝
        if (!component_library_id.empty())
        {
            auto groups = storage::ComponentLibraryRepository(session).find_all();
            if (!groups)
                return std::unexpected(groups.error());
            for (const auto& cl : *groups)
            {
                if (cl.id == component_library_id && (cl.locked || cl.is_protected))
                    return std::unexpected(
                        util::Error::make<Kind::ValidationError>("Library is locked"));
            }
        }
        if (!file_path.empty())
        {
            auto blocked = io::source_write_blocked(session, file_path, component_library_id);
            if (!blocked)
                return std::unexpected(blocked.error());
            if (*blocked)
                return std::unexpected(
                    util::Error::make<Kind::ValidationError>("Library is locked"));
        }
    }

    const bool is_virtual = file_path.empty();
    const std::string expected_key = is_virtual ? std::string{} : storage::source_key(file_path);

    int removed = 0;
    auto drop_rows = [&](storage::DbSession& session) -> util::Result<void>
    {
        removed = 0;
        storage::LibraryRepository lr(session);
        storage::SymbolRepository sr(session);

        // 事务内复核目标存在性、路径身份（file_path/source_key/owner）与锁/保护状态，防止并发改指绕过
        auto libs = lr.find_all();
        if (!libs)
            return std::unexpected(libs.error());
        std::optional<core::LibraryMeta> current_lib;
        for (const auto& l : *libs)
        {
            if (l.id == lib_id)
            {
                current_lib = l;
                break;
            }
        }
        if (!current_lib)
            return std::unexpected(
                util::Error::make<Kind::NotFound>("Library not found: " + lib_id));
        if (current_lib->file_path != file_path || current_lib->source_key != source_key ||
            current_lib->component_library_id != component_library_id)
        {
            return std::unexpected(util::Error::make<Kind::ValidationError>(
                "Library source identity changed concurrently; retry delete"));
        }
        if (!current_lib->component_library_id.empty())
        {
            auto groups = storage::ComponentLibraryRepository(session).find_all();
            if (!groups)
                return std::unexpected(groups.error());
            for (const auto& cl : *groups)
            {
                if (cl.id == current_lib->component_library_id && (cl.locked || cl.is_protected))
                    return std::unexpected(
                        util::Error::make<Kind::ValidationError>("Library is locked"));
            }
        }
        if (!current_lib->file_path.empty())
        {
            auto blocked = io::source_write_blocked(session, current_lib->file_path,
                                                    current_lib->component_library_id);
            if (!blocked)
                return std::unexpected(blocked.error());
            if (*blocked)
                return std::unexpected(
                    util::Error::make<Kind::ValidationError>("Library is locked"));
        }

        auto syms = sr.find_by_library(lib_id);
        if (!syms)
            return std::unexpected(syms.error());
        for (const auto& s : *syms)
        {
            // 任一行删除失败都必须向上传播并回滚整笔事务，不得只少算计数
            if (auto r = sr.remove(s.id()); !r)
                return std::unexpected(r.error());
            removed++;
        }
        if (auto result = lr.remove(lib_id); !result)
            return std::unexpected(result.error());
        return {};
    };

    // 区分“真实文件缺失”与“I/O/权限/非普通文件探测失败”，严禁把探测失败误判为源缺失直接删库行。
    std::string expected_digest;
    if (!is_virtual && delete_file)
    {
        if (expected_key.empty())
            return std::unexpected(util::Error::make<Kind::IoError>(
                "Cannot normalize library source path: " + storage::path_to_utf8(file_path)));

        auto file_lock = io::acquire_source_path_lock(expected_key);
        std::error_code ec;
        const auto sym_st = std::filesystem::symlink_status(file_path, ec);
        bool source_missing = false;
        if (sym_st.type() == std::filesystem::file_type::not_found)
        {
            source_missing = true;
        }
        else if (ec)
        {
            return std::unexpected(util::Error::make<Kind::IoError>(
                "Cannot inspect library source: " + storage::path_to_utf8(file_path) +
                ": error " + std::to_string(ec.value())));
        }
        else
        {
            const auto target_st = std::filesystem::status(file_path, ec);
            if (ec)
                return std::unexpected(util::Error::make<Kind::IoError>(
                    "Cannot inspect library source target: " + storage::path_to_utf8(file_path) +
                    ": error " + std::to_string(ec.value())));
            if (!std::filesystem::is_regular_file(target_st))
                return std::unexpected(util::Error::make<Kind::IoError>(
                    "Library source path is not a regular file: " +
                    storage::path_to_utf8(file_path)));
            std::ifstream in(file_path, std::ios::binary);
            if (!in)
                return std::unexpected(util::Error::make<Kind::IoError>(
                    "Cannot read library source: " + storage::path_to_utf8(file_path)));
            std::string bytes((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
            if (in.bad())
                return std::unexpected(util::Error::make<Kind::IoError>(
                    "Cannot read library source: " + storage::path_to_utf8(file_path)));
            expected_digest = io::content_digest(bytes);
        }

        if (source_missing)
        {
            // 源确实缺失：在仍持有来源锁的情况下借 writer 删除数据库行，防止并发抢建同名文件
            {
                auto borrowed = db_->borrow_writer();
                if (!borrowed)
                    return std::unexpected(borrowed.error());
                auto& session = *borrowed;
                if (auto begun = session.begin(); !begun)
                    return std::unexpected(begun.error());
                if (auto dropped = drop_rows(session); !dropped)
                {
                    (void) session.rollback();
                    return std::unexpected(dropped.error());
                }
                if (auto committed = session.commit(); !committed)
                    return std::unexpected(committed.error());
            }
            file_lock.unlock();
            note_successful_edit_locked();
            return DeleteLibResult{removed, ""};
        }
    }

    // 仅注销 或 空路径虚拟库：不删盘，走显式数据库事务（若带文件路径则按锁序先取来源锁）
    if (!delete_file || is_virtual)
    {
        {
            io::SourcePathLockGuard file_lock;
            if (!expected_key.empty())
                file_lock = io::acquire_source_path_lock(expected_key);
            auto borrowed = db_->borrow_writer();
            if (!borrowed)
                return std::unexpected(borrowed.error());
            auto& session = *borrowed;
            if (auto begun = session.begin(); !begun)
                return std::unexpected(begun.error());
            if (auto dropped = drop_rows(session); !dropped)
            {
                (void) session.rollback();
                return std::unexpected(dropped.error());
            }
            if (auto committed = session.commit(); !committed)
                return std::unexpected(committed.error());
        }
        // 已释放会话与来源锁，在 editing_commit_mutex() 下按规则处理一次历史
        note_successful_edit_locked();
        return DeleteLibResult{removed, ""};
    }

    // 实际删文件：文件删除与行删除同一次 SourceMutationService::apply 变更（持 editing_commit_mutex -> 来源锁 -> writer）
    io::SourceMutationService mutations(*db_);
    auto applied = mutations.apply(
        {io::FileChange{.path = file_path,
                        .remove = true,
                        .expected_digest = expected_digest,
                        .owner = component_library_id}},
        [&](storage::DbSession& session) -> util::Result<void>
        {
            if (!source_key.empty() && source_key != expected_key)
            {
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Library source_key does not match file identity"));
            }
            return drop_rows(session);
        });
    if (!applied)
        return std::unexpected(applied.error());
    note_successful_edit_locked();
    return DeleteLibResult{removed, storage::path_to_utf8(file_path)};
}

// ============================================================
// delete_symbol — uses sexpr::text_util for clean S-expression removal
// ============================================================

util::Result<void> LibraryService::delete_symbol(const core::Uuid& sym_id) {
    std::string sym_name;
    core::LibraryMeta library;
    auto check_target = [&](const storage::DbSession& session, bool initial) -> util::Result<void> {
        auto sym = storage::SymbolRepository(session).find_by_id(sym_id);
        if (!sym)
            return std::unexpected(sym.error());
        auto libs = storage::LibraryRepository(session).find_all();
        if (!libs)
            return std::unexpected(libs.error());
        auto found = std::ranges::find(*libs, sym->library_id(), &core::LibraryMeta::id);
        if (found == libs->end())
            return std::unexpected(util::Error::make<Kind::NotFound>("Library not found"));
        if (!initial && (sym->name() != sym_name || found->id != library.id ||
                         found->component_library_id != library.component_library_id ||
                         found->file_path != library.file_path ||
                         found->source_key != library.source_key))
        {
            return std::unexpected(util::Error::make<Kind::ValidationError>("Symbol source changed"));
        }
        if (!found->file_path.empty())
        {
            auto locked =
                io::source_write_blocked(session, found->file_path, found->component_library_id);
            if (!locked)
                return std::unexpected(locked.error());
            if (*locked)
                return std::unexpected(util::Error::make<Kind::ValidationError>(
                    "Symbol belongs to a locked library"));
        }
        else if (!found->component_library_id.empty())
        {
            auto groups = storage::ComponentLibraryRepository(session).find_all();
            if (!groups)
                return std::unexpected(groups.error());
            for (const auto& group : *groups)
                if (group.id == found->component_library_id && (group.locked || group.is_protected))
                    return std::unexpected(util::Error::make<Kind::ValidationError>(
                        "Symbol belongs to a locked library"));
        }
        if (initial)
        {
            sym_name = sym->name();
            library = *found;
        }
        return {};
    };
    {
        auto session = db_->session();
        if (auto checked = check_target(session, true); !checked)
            return checked;
    }

    const auto& source_file = library.file_path;
    auto remove_row = [&](storage::DbSession& session) -> util::Result<void>
    {
        if (auto checked = check_target(session, false); !checked)
            return checked;
        return storage::SymbolRepository(session).remove(sym_id);
    };

    // 没有源文件（或节点不在文件里）：只删数据库行
    std::string original;
    if (source_file.empty() || !std::filesystem::is_regular_file(source_file)) {
        // 先释放 DB 会话再记历史，保持 editing_commit_mutex -> DB 的锁序。
        {
            auto session = db_->session();
            if (auto begun = session.begin(); !begun)
                return std::unexpected(begun.error());
            if (auto removed = remove_row(session); !removed)
            {
                (void) session.rollback();
                return removed;
            }
            if (auto committed = session.commit(); !committed)
                return std::unexpected(committed.error());
        }
        note_successful_edit();
        return {};
    }
    {
        std::ifstream in(source_file, std::ios::binary);
        if (!in)
            return std::unexpected(util::Error::make<Kind::IoError>(
                "Cannot read symbol source: " + storage::path_to_utf8(source_file)));
        original.assign(std::istreambuf_iterator<char>(in), {});
        if (in.bad())
            return std::unexpected(util::Error::make<Kind::IoError>(
                "Cannot read symbol source: " + storage::path_to_utf8(source_file)));
    }
    auto node_start = sexpr::find_node(original, "symbol", sym_name);
    if (!node_start)
    {
        // 先释放 DB 会话再记历史，保持 editing_commit_mutex -> DB 的锁序。
        {
            auto session = db_->session();
            if (auto begun = session.begin(); !begun)
                return std::unexpected(begun.error());
            if (auto removed = remove_row(session); !removed)
            {
                (void) session.rollback();
                return removed;
            }
            if (auto committed = session.commit(); !committed)
                return std::unexpected(committed.error());
        }
        note_successful_edit();
        return {};
    }
    auto node_end = sexpr::find_matching_paren(original, *node_start);
    if (node_end == std::string_view::npos)
    {
        return std::unexpected(util::Error::make<Kind::ParseError>(
            "Malformed symbol node in " + storage::path_to_utf8(source_file)));
    }

    // 文件删除 + 行删除一起提交：失败时文件与库行都回到原状
    std::string updated = sexpr::remove_node(original, *node_start, node_end + 1);
    io::SourceMutationService mutations(*db_);
    auto applied = mutations.apply(
        {io::FileChange{.path = source_file,
                        .content = std::move(updated),
                        .expected_digest = io::content_digest(original)}},
        remove_row);
    if (!applied)
        return applied;
    note_successful_edit();
    return {};
}

// ============================================================
// merge_into_library — S-expression helpers + merge logic
// ============================================================

static bool needs_quote(const std::string& s) {
    if (s.empty()) return true;
    for (char c : s)
        if (c == ' ' || c == '"' || c == '(' || c == ')' || c == '\n' || c == '\t' || c == '\r')
            return true;
    return false;
}

static std::string atom_or_string(const std::string& s) {
    if (needs_quote(s)) return "\"" + s + "\"";
    return s;
}

static std::string fmt2(double v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.2f", v);
    return buf;
}

static std::string write_property(const std::string& name, const std::string& val,
                                   double x, double y, bool hide) {
    std::string s = "\t\t\t(property \"" + name + "\" " + atom_or_string(val) + "\n"
                    "\t\t\t\t(at " + fmt2(x) + " " + fmt2(y) + " 0)\n"
                    "\t\t\t\t(effects\n"
                    "\t\t\t\t\t(font (size 1.27 1.27))\n";
    if (hide && name != "Reference" && name != "Value")
        s += "\t\t\t\t\t(hide yes)\n";
    s += "\t\t\t\t)\n\t\t\t)\n";
    return s;
}

util::Result<int> LibraryService::merge_into_library(const std::filesystem::path& source_sym,
                                                      const std::filesystem::path& target_sym) {
    auto src = parser::SymbolLibParser::parse(source_sym);
    if (!src || src->items.empty())
    {
        kforge::util::log_info{}("MERGE: no symbols in source");
        return 0;
    }

    std::string target_text;
    if (std::filesystem::exists(target_sym)) {
        std::ifstream tf(target_sym, std::ios::binary);
        if (!tf.is_open())
            return std::unexpected(util::Error::make<Kind::IoError>("Cannot open: " + target_sym.string()));
        std::stringstream buf;
        buf << tf.rdbuf();
        target_text = buf.str();
    }

    auto last_paren = target_text.find_last_of(')');
    if (last_paren == std::string::npos) {
        target_text = "(kicad_symbol_lib\n  (version 20231120)\n  (generator KiCad_Forge)\n)\n";
        last_paren = target_text.find_last_of(')');
    }

    std::string insertion;
    for (auto& sym : src->items) {
        std::string name = sym.name();
        std::string val = sym.default_value().empty() ? name : sym.default_value();
        std::string ref = sym.reference_prefix().empty() ? "U" : sym.reference_prefix();

        insertion += "\n\t(symbol " + atom_or_string(name) + "\n";
        if (sym.pin_count() > 0) insertion += "\t\t(pin_names (offset 1.016))\n";
        insertion += "\t\t(exclude_from_sim no)\n\t\t(in_bom yes)\n\t\t(on_board yes)\n";
        insertion += write_property("Reference", ref, 0, 7.62, false);
        insertion += write_property("Value", val, 0, 2.54, false);
        if (!sym.footprint().empty())
            insertion += write_property("Footprint", sym.footprint(), 0, -2.54, true);
        if (!sym.datasheet().empty())
            insertion += write_property("Datasheet", sym.datasheet(), 0, -7.62, true);
        if (!sym.description().empty())
            insertion += write_property("Description", sym.description(), 0, -12.7, true);
        if (!sym.mpn().empty())
            insertion += write_property("MPN", sym.mpn(), 0, -17.78, true);
        if (!sym.Kicad_Forge_ID().empty())
            insertion += write_property("Kicad_Forge_ID", sym.Kicad_Forge_ID(), 0, -22.86, true);
        if (!sym.Pre_Kicad_Forge_ID().empty())
            insertion += write_property("Pre_Kicad_Forge_ID", sym.Pre_Kicad_Forge_ID(), 0, -25.4, true);

        insertion += "\t\t(symbol " + atom_or_string(name + "_0_1") + "\n"
                     "\t\t\t(pin_numbers hide)\n\t\t\t(pin_names hide)\n"
                     "\t\t\t(rectangle (start -5.08 5.08) (end 5.08 -5.08)\n"
                     "\t\t\t\t(stroke (width 0.254) (type default))\n"
                     "\t\t\t\t(fill (type background))\n\t\t\t)\n";

        int n = sym.pin_count();
        if (n == 0) n = 3;
        for (int i = 0; i < n; i++) {
            std::string pin_num, pin_name, etype;
            if (i < (int)sym.pins().size()) {
                auto& p = sym.pins()[i];
                pin_num = p.number;
                pin_name = p.name;
                etype = p.electrical_type;
            }
            if (pin_num.empty() || pin_num == "unspecified") pin_num = std::to_string(i + 1);
            if (pin_name.empty()) pin_name = pin_num;
            if (etype.empty()) etype = "passive";
            double py = 3.81 - i * 2.54;
            bool left = (i < n / 2);
            double px = left ? -7.62 : 7.62;
            double ang = left ? 0.0 : 180.0;
            if (etype.find(' ') == std::string::npos) etype += " line";
            insertion += "\t\t\t(pin " + etype + "\n"
                         "\t\t\t\t(at " + fmt2(px) + " " + fmt2(py) + " " + fmt2(ang) + ")\n"
                         "\t\t\t\t(length 2.54)\n"
                         "\t\t\t\t(name " + atom_or_string(pin_name) + "\n"
                         "\t\t\t\t\t(effects (font (size 1.27 1.27)))\n\t\t\t\t)\n"
                         "\t\t\t\t(number " + atom_or_string(pin_num) + "\n"
                         "\t\t\t\t\t(effects (font (size 1.27 1.27)))\n\t\t\t\t)\n\t\t\t)\n";
        }
        insertion += "\t\t)\n\t)\n";
    }

    target_text.insert(last_paren, insertion);

    // 目标文件的改写同样归统一变更服务：备份、日志、失败回退都有据可查。
    // 目标是新文件时允许不存在；已存在则必须是已登记来源（或调用方先登记）。
    std::error_code exists_error;
    bool existed = std::filesystem::is_regular_file(target_sym, exists_error) && !exists_error;
    io::FileChange change{.path = target_sym,
                          .content = std::move(target_text),
                          .allow_missing = !existed};
    io::SourceMutationService mutations(*db_);
    auto written = mutations.apply({std::move(change)},
                                   [](storage::DbSession&) -> util::Result<void> { return {}; });
    if (!written)
        return std::unexpected(written.error());
    kforge::util::log_info{}("MERGED: {} symbols into {}", src->items.size(), target_sym.string());
    return (int)src->items.size();
}

// ============================================================
// patch_kf_id_to_file — 走统一变更服务落盘（读/改在锁外完成）
// ============================================================

int LibraryService::patch_kf_id_to_file(
    const std::filesystem::path& sym_file,
    const std::unordered_map<std::string, std::string>& name_to_kf_id) {
    if (!std::filesystem::is_regular_file(sym_file)) return 0;
    std::ifstream in(sym_file, std::ios::binary);
    if (!in.is_open()) return 0;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    std::string original = text;
    int patched = sexpr::patch_kf_id_content(text, name_to_kf_id);
    if (patched == 0) return 0;

    io::SourceMutationService mutations(*db_);
    auto written = mutations.apply({io::FileChange{.path = sym_file,
                                                   .content = std::move(text),
                                                   .expected_digest = io::content_digest(original)}},
                                   [](storage::DbSession&) -> util::Result<void> { return {}; });
    if (!written)
    {
        kforge::util::log_error{}("KF ID write failed for {}: {}", sym_file.string(),
                                  written.error().format_message());
        return 0;
    }
    return patched;
}

// ============================================================
// Stats queries
// ============================================================

util::Result<int> LibraryService::symbol_count() const {
    return db_->with_read_snapshot(
        [](const storage::ReadSnapshot& snap) -> util::Result<int> {
            return storage::SymbolRepository(snap).count_checked();
        });
}

util::Result<int> LibraryService::footprint_count() const {
    return db_->with_read_snapshot(
        [](const storage::ReadSnapshot& snap) -> util::Result<int> {
            return storage::FootprintRepository(snap).count_checked();
        });
}

util::Result<int> LibraryService::model_3d_count() const {
    return db_->with_read_snapshot(
        [](const storage::ReadSnapshot& snap) -> util::Result<int> {
            return storage::Model3DRepository(snap).count_checked();
        });
}

}  // namespace kforge::services
