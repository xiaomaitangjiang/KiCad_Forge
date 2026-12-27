#include "core/model/footprint.h"
#include "core/model/symbol.h"
#include "correspondence/checker.h"
#include "core/io/parser/footprint_parser.h"
#include "core/io/parser/symbol_lib_parser.h"
#include "core/io/sexpr/path_util.h"
#include "core/io/sexpr/text_util.h"
#include "core/io/source_mutation.h"
#include "core/model/type_registry.h"
#include "interface/service/import/pipeline.h"
#include "interface/service/import/source_path.h"
#include "interface/service/library/source_policy.h"
#include "core/db/database.h"
#include "core/repo/repositories.h"
#include "util/logger.h"
#include "util/error.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <sqlite3.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;

namespace kforge::services
{

namespace
{
/// 已有类型身份（内置 / custom / 未注册历史 ID）一律保护：只有 SQL NULL/空串
/// 与字面 "Unknown" 属于「还没有类型」，才允许被配置候选补齐。
bool is_known_type(const std::string& raw_type_id)
{
    return !raw_type_id.empty()
           && raw_type_id != core::builtin_component_id(core::ComponentType::Unknown);
}

std::string unknown_type_id()
{
    return core::builtin_component_id(core::ComponentType::Unknown);
}

/// 一次导入操作里允许保留的告警/错误明细条数（计数不受影响，不停止扫描）
void add_message(std::vector<std::string>& messages, std::string message)
{
    if (messages.size() < kMaxReportMessages)
        messages.push_back(std::move(message));
}

/// 错误/告警统一通道：完整计数永远在明细上限之外先加，再有限保存文本。
/// 任何错误都必须经这里记账，避免「只 push 了一条消息但计数没跟上」。
void report_error(ImportPipeline::ImportCounts& counts, std::string message)
{
    counts.error_count++;
    add_message(counts.errors, std::move(message));
}

void report_warning(ImportPipeline::ImportCounts& counts, std::string message)
{
    counts.warning_count++;
    add_message(counts.warnings, std::move(message));
}

void report_error(ImportPipeline::Result& result, std::string message)
{
    result.error_count++;
    add_message(result.errors, std::move(message));
}

/// 事务控制语句（SAVEPOINT / RELEASE / ROLLBACK TO）：失败必须让调用方终止整批，
/// 不能继续在状态不明的连接上假提交。直接走 SQLite 官方语句，不自建事务框架。
util::Result<void> exec_control(sqlite3* handle, const char* sql)
{
    if (sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        return util::Result<void>(std::unexpected(util::Error::make<util::Error::Kind::DbError>(
            std::string(sql) + ": " + (handle != nullptr ? sqlite3_errmsg(handle)
                                                         : "no connection"))));
    return {};
}

/// 未匹配以外的「作废/被保护」决策要能解释：状态 + 规则 reason + 来源定位。
std::string decision_message(const std::string& where, const core::Symbol& symbol,
                             const classifier::Decision& decision)
{
    std::string message = where + " '" + symbol.name() + "': "
                          + classifier::match_status_name(decision.status);
    if (!decision.reason.empty())
        message += " (" + decision.reason + ")";
    return message;
}

/// 把一个符号条目的决策计入计数；返回是否属于「要写回」的候选。
void count_decision(ImportPipeline::ImportCounts& counts, const core::Symbol& symbol,
                    const std::string& where, const classifier::Decision& decision)
{
    using classifier::MatchStatus;
    switch (decision.status)
    {
        case MatchStatus::Matched: counts.matched++; break;
        case MatchStatus::Unmatched: counts.unmatched++; break;
        case MatchStatus::Conflict:
            counts.conflicts++;
            report_warning(counts, decision_message(where, symbol, decision));
            break;
        case MatchStatus::InputTooLong:
            counts.input_too_long++;
            report_warning(counts, decision_message(where, symbol, decision));
            break;
        case MatchStatus::EvaluationLimit:
            counts.evaluation_limited++;
            report_warning(counts, decision_message(where, symbol, decision));
            break;
        case MatchStatus::EvaluationError:
            counts.evaluation_errors++;
            report_warning(counts, decision_message(where, symbol, decision));
            break;
    }
}

/// 新行 / 旧行的类型合并：只有「真已知身份」被保护 —— 非空且不是字面 "Unknown"
/// （内置、custom、认不出的历史 raw ID 都算已知）。还没有类型（NULL/空串/Unknown）
/// 的旧行在 core 给出 Matched 候选时才补齐；其余状态（unmatched/conflict/limit/
/// error）保留旧原值。新行未匹配才落 "Unknown" 占位。
std::string merge_component_type(const std::string& previous_type_id,
                                 const classifier::Decision& decision, bool new_row)
{
    if (is_known_type(previous_type_id)) return previous_type_id;
    if (decision.matched() && !decision.type_id.empty()) return decision.type_id;
    if (previous_type_id.empty() && new_row) return unknown_type_id();
    return previous_type_id;   // 旧行的空/Unknown 原样保留，不规范化成别的值
}

/// 把一条来源的决策计数合并进聚合计数（明细上限同样适用，计数先加）
void merge_counts(ImportPipeline::ImportCounts& target, const ImportPipeline::ImportCounts& from)
{
    target.symbols += from.symbols;
    target.footprints += from.footprints;
    target.skipped += from.skipped;
    target.failed_files += from.failed_files;
    target.error_count += from.error_count;
    target.warning_count += from.warning_count;
    target.matched += from.matched;
    target.unmatched += from.unmatched;
    target.conflicts += from.conflicts;
    target.input_too_long += from.input_too_long;
    target.evaluation_limited += from.evaluation_limited;
    target.evaluation_errors += from.evaluation_errors;
    for (const auto& message : from.errors)
        add_message(target.errors, message);
    for (const auto& message : from.warnings)
        add_message(target.warnings, message);
}

// Map a 3D model file extension to its format name ("" = not a model)
}  // namespace

// ============================================================
// operator| — accumulate steps
// ============================================================

ImportPipeline& ImportPipeline::operator|(symbols_from src)
{
    pending_symbols_.push_back(std::move(src));
    return *this;
}
ImportPipeline& ImportPipeline::operator|(footprints_from src)
{
    pending_footprints_.push_back(std::move(src));
    return *this;
}
ImportPipeline& ImportPipeline::operator|(models_from src)
{
    pending_models_.push_back(std::move(src));
    return *this;
}
ImportPipeline& ImportPipeline::operator|(progress p)
{
    progress_fn_ = std::move(p);
    return *this;
}

// ============================================================
// execute — run all accumulated steps in order
// ============================================================

ImportPipeline::Result ImportPipeline::operator|(execute_t /*unused*/)
{
    report_progress("scanning", 0, 0);
    try
    {
        auto result = execute_steps();
        report_progress(cancelled() ? "cancelled" : result.ok() ? "done" : "failed", 0, 0);
        return result;
    }
    catch (...)
    {
        report_progress("failed", 0, 0);
        throw;
    }
}

void ImportPipeline::report_progress(const std::string& phase, int completed, int total) const
{
    if (progress_fn_.fn)
        progress_fn_.fn(phase, completed, total);
}

ImportPipeline::Result ImportPipeline::execute_steps()
{
    Result r;

    // 取消的空操作保持原空返回：不领取快照、不消费任何来源
    if (cancelled())
    {
        return r;
    }

    // 配置错误先于任何快照读取/库行写入拒绝；不能把普通文件当空目录后
    // 继续重算整个数据库的关系。符号路径允许精确指向一个 .kicad_sym。
    for (const auto& source : pending_symbols_)
    {
        auto valid = validate_library_source_path(source.dir, LibrarySourceKind::Symbols);
        if (!valid) report_error(r, valid.error().format_message());
    }
    for (const auto& source : pending_footprints_)
    {
        auto valid = validate_library_source_path(source.dir, LibrarySourceKind::Footprints);
        if (!valid) report_error(r, valid.error().format_message());
    }
    for (const auto& source : pending_models_)
    {
        auto valid = validate_library_source_path(source.dir, LibrarySourceKind::Models);
        if (!valid) report_error(r, valid.error().format_message());
    }
    if (!r.ok()) return r;

    if (db_->writer_halted())
    {
        report_error(r, "import paused because database writer is halted: " +
                            db_->writer_halt_reason());
        return r;
    }

    // 健康门：一次 execute 只领取一次已保存配置的业务快照，失败时在任何写入
    // （库行 / 符号 / 封装 / imported_files / 源文件改写）之前明确报错。
    // 只有可能读到符号的步骤（symbols_from / footprints_from —— 封装目录里同样
    // 可能有 .kicad_sym）才依赖元件类型配置；纯 models_from 不做类型决策，
    // 坏 / 未 load 的 store 不能拦住它。
    std::shared_ptr<const classifier::MatchingSnapshot> snapshot;
    if (!pending_symbols_.empty() || !pending_footprints_.empty())
    {
        auto acquired = matching_store_->acquire_business_snapshot();
        if (!acquired)
        {
            report_error(r, "import blocked: matching config is not healthy: "
                                + acquired.error().format_message());
            return r;
        }
        // lease 持有到所有阶段（含最终 commit/rollback）结束才释放
        snapshot = std::move(*acquired);
    }

    // Load per-file mtime snapshots once — file_unchanged()/record_file() then
    // hit memory instead of one SQLite query per file
    {
        auto borrowed = db_->borrow_writer();
        if (!borrowed)
        {
            report_error(r, "import blocked: " + borrowed.error().format_message());
            return r;
        }
        auto& session = *borrowed;
        if (force_reimport_)
        {
            bool already_dirty = false;
            if (sqlite3_exec(session.handle(), "SELECT dirty FROM import_link_state WHERE id=1",
                             [](void* out, int, char** values, char**)
                             {
                                 *static_cast<bool*>(out) = values[0] && values[0][0] == '1';
                                 return 0;
                             },
                             &already_dirty, nullptr) != SQLITE_OK)
            {
                report_error(r, "link phase: " + std::string(sqlite3_errmsg(session.handle())));
                return r;
            }
            if (!already_dirty)
            {
                if (auto begun = session.begin(); !begun)
                {
                    report_error(r, "link phase: " + begun.error().format_message());
                    return r;
                }
                auto mark = exec_control(session.handle(),
                    "UPDATE import_link_state SET dirty=1 WHERE id=1 AND dirty=0");
                if (!mark)
                {
                    (void) session.rollback();
                    report_error(r, "link phase: " + mark.error().format_message());
                    return r;
                }
                if (auto committed = session.commit(); !committed)
                {
                    report_error(r, "link phase: " + committed.error().format_message());
                    return r;
                }
            }
        }
        storage::ImportedFilesRepository ifr(session);
        if (auto snapshots = ifr.all())
        {
            file_mtimes_ = std::move(*snapshots);
        }
        else
        {
            // 读不到快照就不是「没有已导入文件」：增量判断会失真，必须先报错
            report_error(r, "cannot read imported_files snapshots: "
                                + snapshots.error().format_message());
            return r;
        }
    }

    // 3D model roots for resolving ${KICADx_3DMODEL_DIR} references
    model_roots_.clear();
    for (auto& m : pending_models_)
    {
        model_roots_.push_back(m.dir);
    }
    model_ref_imported_ = 0;
    imported_model_ids_.clear();

    /// 一条来源的局部计数并进聚合结果：完整计数先并入，明细只保留前 100 条
    auto absorb_counts = [&r](const ImportCounts& info)
    {
        r.symbols += info.symbols;
        r.footprints += info.footprints;
        r.skipped += info.skipped;
        r.failed_files += info.failed_files;
        r.error_count += info.error_count;
        r.warning_count += info.warning_count;
        r.matched += info.matched;
        r.unmatched += info.unmatched;
        r.conflicts += info.conflicts;
        r.input_too_long += info.input_too_long;
        r.evaluation_limited += info.evaluation_limited;
        r.evaluation_errors += info.evaluation_errors;
        for (const auto& message : info.errors)
            add_message(r.errors, message);
        for (const auto& message : info.warnings)
            add_message(r.warnings, message);
    };
    auto absorb = [&absorb_counts](const ImportDirResult& sr) { absorb_counts(sr.info); };

    // Phase 1: Import symbols
    for (auto& s : pending_symbols_)
    {
        if (cancelled())
        {
            break;
        }
        absorb(import_directory(s.dir, s.comp_lib_id, snapshot.get()));
    }

    // In-memory pools loaded once via isolated read snapshot — replace per-file
    // find_by_name / find_by_path SQLite queries during the footprint phase
    {
        const auto pool_wait_started = std::chrono::steady_clock::now();
        std::vector<core::Footprint> footprints;
        std::vector<core::Model3D> models;
        auto loaded = db_->with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                auto fps = storage::FootprintRepository(snap).find_all();
                if (!fps)
                    return std::unexpected(fps.error());
                auto rows = storage::Model3DRepository(snap).find_all();
                if (!rows)
                    return std::unexpected(rows.error());
                footprints = std::move(*fps);
                models = std::move(*rows);
                return {};
            });
        const auto pool_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - pool_wait_started);
        kforge::util::log_debug{}("import: footprint pool snapshot acquired after {} ms",
                                  pool_wait.count());
        if (!loaded)
        {
            report_error(r, "cannot load footprint/model pool: " + loaded.error().format_message());
            return r;
        }
        fp_by_source_.clear();
        for (auto& f : footprints)
        {
            auto key = f.source_key();
            if (key.empty())
                key = storage::existing_source_key(storage::path_from_utf8(f.library_path()));
            if (key.empty())
                continue;  // 无来源的旧行不参与按来源刷新
            fp_by_source_.emplace(key, std::move(f));
        }
        models_pool_.clear();
        for (auto& m : models)
        {
            const std::string utf8 = storage::path_to_utf8(m.file_path());
            models_pool_.seed_without_file_id(utf8, std::move(m));
        }
    }

    // Phase 2: Import footprints — resolve (model ...) reference paths against
    // the footprint dir + model roots, import the file (source="footprint_ref")
    // and link explicitly. No stem fallback.
    for (auto& f : pending_footprints_)
    {
        if (cancelled())
        {
            break;
        }
        // 该目录同样可能含 .kicad_sym：符号计数与错误一个都不能丢
        absorb(import_directory(f.dir, "", snapshot.get()));
    }

    // Phase 3: Scan 3D model directories AFTER footprints — the in-memory
    // hash pool (models_by_path_) now contains the ref-imported models and skips them
    for (auto& m : pending_models_)
    {
        if (cancelled())
        {
            break;
        }
        // 每个模型文件一个真实事务：insert/update 与快照一起提交才算成功；
        // 失败只影响那一条，错误与失败文件数照实并入报告
        auto scan = scan_3d_models(m.dir);
        r.models_3d += scan.imported;
        // 旧口径：Result.skipped 只数符号/封装；模型 scan 的 skipped 是私有
        // 计数，只进 scan 内部日志，不得透传污染旧计数（U04-B1 回归守护）
        absorb_counts(scan.counts);
    }

    // Models imported from explicit footprint refs during Phase 2
    r.models_3d += model_ref_imported_;

    // Phase 4: 关联重算 —— 源文件里的 Footprint 属性是唯一依据。
    // 候选按「来源库/封装名」与「裸封装名」两种键聚合，多行不能互相覆盖；
    // 只有唯一候选才自动关联，歧义/缺失一律不猜。
    //
    if (!cancelled())
    {
        // 关联处理的是数据库行，没有可对应的来源文件总数，只发布阶段。
        report_progress("linking", 0, 0);
        if (cancelled()) return r;
        auto borrowed = db_->borrow_writer();
        if (!borrowed)
        {
            report_error(r, "link phase: " + borrowed.error().format_message());
            return r;
        }
        auto& session = *borrowed;
        auto read_flag = [&](const char* sql) -> util::Result<bool>
        {
            bool result = false;
            if (sqlite3_exec(session.handle(), sql, [](void* out, int, char** values, char**) {
                    *static_cast<bool*>(out) = values[0] && values[0][0] == '1';
                    return 0;
                }, &result, nullptr) != SQLITE_OK)
                return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                    sqlite3_errmsg(session.handle())));
            return result;
        };
        if (!force_reimport_ && r.ok())
        {
            auto clean = read_flag("SELECT dirty=0 AND NOT EXISTS(SELECT 1 FROM footprints "
                "WHERE COALESCE(source_key,'')='' AND COALESCE(library_path,'')<>'') "
                "FROM import_link_state WHERE id=1");
            if (!clean) { report_error(r, "link phase: " + clean.error().format_message()); return r; }
            if (*clean) return r;
        }
        // Persist the retry obligation in an explicit short transaction only when dirty=0.
        {
            auto already_dirty = read_flag("SELECT dirty=1 FROM import_link_state WHERE id=1");
            if (!already_dirty)
            {
                report_error(r, "link phase: " + already_dirty.error().format_message());
                return r;
            }
            if (!*already_dirty)
            {
                if (auto begun = session.begin(); !begun)
                {
                    report_error(r, "link phase: " + begun.error().format_message());
                    return r;
                }
                if (auto mark = exec_control(session.handle(),
                        "UPDATE import_link_state SET dirty=1 WHERE id=1 AND dirty=0"); !mark)
                {
                    (void) session.rollback();
                    report_error(r, "link phase: " + mark.error().format_message());
                    return r;
                }
                if (auto committed = session.commit(); !committed)
                {
                    report_error(r, "link phase: " + committed.error().format_message());
                    return r;
                }
            }
        }
        if (!r.ok())
        {
            // An earlier batch failed. Preserve its retry flag and avoid starting
            // a write transaction when no relationship can be added or removed.
            auto empty = read_flag("SELECT NOT EXISTS(SELECT 1 FROM symbol_footprint_links) AND "
                "(NOT EXISTS(SELECT 1 FROM footprints) OR NOT EXISTS(SELECT 1 FROM symbols))");
            if (!empty) { report_error(r, "link phase: " + empty.error().format_message()); return r; }
            if (*empty) return r;
        }
        if (auto begun = session.begin(); !begun)
        {
            report_error(r, "link phase: " + begun.error().format_message());
            return r;
        }
        auto footprints = storage::FootprintRepository(session).find_all_for_index();
        if (!footprints)
        {
            report_error(r, "link phase: " + footprints.error().format_message());
            return r;
        }
        std::unordered_set<std::string> sources;
        std::unordered_map<std::string, std::vector<core::Uuid>> fp_ids_by_ref;
        std::unordered_map<std::string, std::vector<core::Uuid>> fp_ids_by_name;
        for (const auto& fp : *footprints)
        {
            auto key = fp.source_key();
            if (key.empty()) key = storage::existing_source_key(fp.library_path());
            if (key.empty() || !sources.insert(std::move(key)).second) continue;
            fp_ids_by_ref[fp.footprint_lib_name() + "/" + fp.name()].push_back(fp.id());
            fp_ids_by_name[fp.name()].push_back(fp.id());
        }

        auto candidates_for = [&](const std::string& reference)
        {
            std::vector<core::Uuid> candidates;
            auto append = [&candidates](const std::vector<core::Uuid>& source)
            {
                for (const auto& id : source)
                {
                    if (std::find(candidates.begin(), candidates.end(), id) == candidates.end())
                        candidates.push_back(id);
                }
            };
            auto lib_name = storage::footprint_lib_name_of(reference);
            if (!lib_name.empty())
            {
                // 带库前缀的引用只在指定库里找；找不到就是不解析，
                // 不能退化成裸名字去别的库（或同名库）里猜一个
                std::string short_name = reference.substr(lib_name.size() + 1);
                if (auto it = fp_ids_by_ref.find(lib_name + "/" + short_name);
                    it != fp_ids_by_ref.end())
                {
                    append(it->second);
                }
            }
            else if (auto it = fp_ids_by_name.find(reference); it != fp_ids_by_name.end())
            {
                // 引用本来就没有库前缀，才按裸封装名找
                append(it->second);
            }
            return candidates;
        };

        storage::RelationshipRepository rr(session);

        // 关系逐行读取：同一符号的多条关联不会被单值 map 覆盖
        std::unordered_map<std::string,
                           std::vector<storage::RelationshipRepository::SymbolLinkRow>>
            links_by_symbol;
        if (auto rows = rr.find_all_symbol_link_rows())
        {
            for (auto& row : *rows)
                links_by_symbol[row.symbol_id].push_back(std::move(row));
        }
        else
        {
            // 读不全现有关系就等于不知道哪些关联是人工绑的：拿空集合继续
            // 会把人工关系当成不存在而另加一条，必须原地停下
            kforge::util::log_error{}("Import link phase: {}",
                                      rows.error().format_message());
            report_error(r, "link phase: " + rows.error().format_message());
            return r;
        }

        struct PendingLinks
        {
            std::string symbol_id;
            std::vector<std::string> remove_ids;
            std::string add_id;
        };
        std::vector<PendingLinks> pending;

        storage::SymbolRepository sym_repo(session);
        auto syms = sym_repo.find_footprint_references();
        if (!syms)
        {
            kforge::util::log_error{}("Import link phase: {}", syms.error().format_message());
            report_error(r, "link phase: " + syms.error().format_message());
            return r;  // 符号读不全同样不能拿半截清单重算关系
        }
        else
        {
            for (auto& sym : *syms)
            {
                const std::string& reference = sym.footprint_ref;
                std::vector<core::Uuid> candidates =
                    reference.empty() ? std::vector<core::Uuid>{} : candidates_for(reference);
                // 空 / 不存在 / 歧义 → 不自动关联
                std::string resolved =
                    candidates.size() == 1 ? candidates.front() : std::string();

                PendingLinks item;
                item.symbol_id = sym.id;
                bool resolved_kept = false;
                if (auto it = links_by_symbol.find(sym.id); it != links_by_symbol.end())
                {
                    for (const auto& link : it->second)
                    {
                        bool keep = false;
                        if (link.link_type != "imported")
                        {
                            // 人工/插件关系：仍对应当前引用就保留精确 UUID，
                            // 即使同名候选不止一个。
                            keep = std::find(candidates.begin(), candidates.end(),
                                             link.footprint_id) != candidates.end();
                        }
                        else
                        {
                            // 正确的自动关系已经是最终状态：保留行身份与时间戳，
                            // 只修正目标、歧义或置信度确实变化的关系。
                            keep = !resolved.empty() && link.footprint_id == resolved
                                   && link.confidence == 1.0;
                        }
                        if (keep)
                        {
                            if (link.footprint_id == resolved)
                                resolved_kept = true;
                        }
                        else
                        {
                            item.remove_ids.push_back(link.footprint_id);
                        }
                    }
                }
                if (!resolved.empty() && !resolved_kept)
                    item.add_id = resolved;
                if (!item.remove_ids.empty() || !item.add_id.empty())
                    pending.push_back(std::move(item));
            }
        }

        // A failed source phase leaves the durable retry flag set. With no
        // relationship changes there is nothing to commit in this transaction.
        if (pending.empty() && !r.ok()) return r;
        bool failed = false;
        for (auto& item : pending)
        {
            if (cancelled()) break;
            for (const auto& fp_id : item.remove_ids)
            {
                if (auto unlinked = rr.unlink_symbol_footprint(item.symbol_id, fp_id);
                    !unlinked)
                {
                    kforge::util::log_error{}("Import link phase: {}",
                                              unlinked.error().format_message());
                    report_error(r, "link phase: " + unlinked.error().format_message());
                    failed = true;
                    break;
                }
            }
            if (failed)
                break;
            if (!item.add_id.empty())
            {
                if (auto linked =
                        rr.link_symbol_to_footprint(item.symbol_id, item.add_id,
                                                    "imported", 1.0);
                    !linked)
                {
                    kforge::util::log_error{}("Import link phase: {}",
                                              linked.error().format_message());
                    report_error(r, "link phase: " + linked.error().format_message());
                    failed = true;
                    break;
                }
            }
        }
        if (failed)
        {
            (void) session.rollback();  // 失败保留原关系，不提交半截
        }
        else if (cancelled())
        {
            (void) session.rollback();  // 取消同样不能提交半截关系
            kforge::util::log_warn{}("Import link phase: cancelled, links left unchanged");
        }
        else
        {
            if (r.ok())
            {
                auto clear = exec_control(session.handle(), "UPDATE import_link_state SET dirty=0 WHERE id=1");
                if (!clear)
                {
                    report_error(r, "link phase: " + clear.error().format_message());
                    return r;
                }
            }
            if (cancelled()) return r;
            if (auto committed = session.commit(); !committed)
            {
                report_error(r, "link phase commit: " + committed.error().format_message());
            }
        }
    }

    return r;
}

// ============================================================
// Import implementations 
// ============================================================

IMP_Result ImportPipeline::import_symbol_library(const std::string& path_str,
                                                 const std::string& comp_lib_id,
                                                 const classifier::MatchingSnapshot* snapshot,
                                                 ImportCounts& counts)
{
    auto lib = parse_symbol_library(path_str);
    if (!lib) return imp_failed(lib.error().format_message());
    if (!*lib) return imp_skipped();
    return write_symbol_library(**lib, comp_lib_id, snapshot, counts);
}

util::Result<ImportPipeline::SourceStamp> ImportPipeline::source_stamp(const fs::path& path,
                                                                       bool compute_digest)
{
    std::error_code error;
    auto modified = fs::last_write_time(path, error);
    if (error)
        return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
            "cannot identify import source: " + storage::path_to_utf8(path)));
    auto size = fs::file_size(path, error);
    if (error)
        return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
            "cannot identify import source size: " + storage::path_to_utf8(path)));
    auto key = storage::existing_source_key(path);
    if (key.empty())
        return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
            "cannot identify import source: " + storage::path_to_utf8(path)));
    std::string digest;
    if (compute_digest)
    {
        auto hash = io::file_content_digest(path, size);
        if (!hash)
            return std::unexpected(hash.error());
        digest = std::move(*hash);
    }
    return SourceStamp{modified, size, std::move(key), std::move(digest)};
}

bool ImportPipeline::same_source_stamp(const SourceStamp& a, const SourceStamp& b) noexcept
{
    if (a.key != b.key || a.modified != b.modified || a.size != b.size)
        return false;
    if (!a.digest.empty() && !b.digest.empty() && a.digest != b.digest)
        return false;
    return true;
}

util::Result<std::optional<ImportPipeline::ParsedSymbolLib>> ImportPipeline::parse_symbol_library(
    const std::string& path_str)
{
    fs::path path = storage::path_from_utf8(path_str);

    // 复用同一来源路径锁保护文件读取，防止消费刚替换、尚未提交的源文件；读完即释放。
    const std::string lock_key = storage::source_key(path);
    if (lock_key.empty())
        return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
            "cannot normalize import source: " + storage::path_to_utf8(path)));
    auto file_lock = io::acquire_source_path_lock(lock_key);

    // Per-file mtime snapshot — skip parsing entirely when unchanged
    if (file_unchanged(path))
    {
        return std::nullopt;
    }

    auto stamp = source_stamp(path, /*compute_digest=*/true);
    if (!stamp) return std::unexpected(stamp.error());
    auto result = parser::SymbolLibParser::parse_import(path);
    file_lock.unlock();
    if (!result)
    {
        kforge::util::log_warn{}("SYM PARSE FAIL: {} -> {}", path_str,
                                 util::error_formatter(result.error()));
        return std::unexpected(result.error());  // not recorded — retried next run
    }

    ParsedSymbolLib lib;
    lib.path = path;
    lib.stamp = std::move(*stamp);
    lib.lib_name = result->name.empty() ? path.stem().string() : result->name;
    lib.items = std::move(result->items);
    return std::optional<ParsedSymbolLib>(std::move(lib));
}

IMP_Result ImportPipeline::write_symbol_library(ParsedSymbolLib& lib,
                                                const std::string& comp_lib_id,
                                                const classifier::MatchingSnapshot* snapshot,
                                                ImportCounts& counts)
{
    const fs::path& path = lib.path;
    kforge::util::log_info{}("IMPORT: {} -> {} items", path.string(), lib.items.size());

    // 决策在取得 DbSession 之前算好：匹配在不可变快照上做，各自独立 scratch/预算，
    // 不持 DBsession、不持配置锁；导入写批里只做「合并 + 写入」。
    // （并行解析阶段通常已经算过，这里只是补齐直接调用这条路径。）
    if (snapshot != nullptr && lib.decisions.size() != lib.items.size())
    {
        lib.decisions.clear();
        classifier::RegexSession regex;
        lib.decisions.reserve(lib.items.size());
        for (const auto& item : lib.items)
            lib.decisions.push_back(
                snapshot->evaluate(classifier::MatchSample::from_symbol(item), regex));
    }

    // 决策计数先攒在局部，只有整库事务真的提交成功才对外发布
    ImportCounts decided;
    int imported = 0;
    bool locked = false;
    std::optional<int64_t> snapshot_mtime;
    {
        // 统一锁序：先取本次来源锁，再借 writer，持锁至提交或撤销
        auto file_lock = io::acquire_source_path_lock(lib.stamp.key);
        auto borrowed = db_->borrow_writer();
        if (!borrowed)
        {
            return imp_failed(borrowed.error().format_message());
        }
        auto& session = *borrowed;
        // 一个符号库的完整导入 = 一个事务：库行、每条符号行、源锁检查与
        // mtime 快照要么一起提交，要么由 DbSession 析构整体回滚
        if (auto begun = session.begin(); !begun)
        {
            return imp_failed(begun.error().format_message());
        }
        // 写前先做轻量元数据预检快速拦截已变更文件；完整内容摘要复核在全部 DML 之后、
        // session.commit() 之前执行，防止 DML 期间发生同戳同长替换且避免写锁内重复读盘。
        {
            std::error_code ec;
            const auto pre_mtime = fs::last_write_time(path, ec);
            const auto pre_size = ec ? std::uintmax_t{0} : fs::file_size(path, ec);
            if (ec || pre_mtime != lib.stamp.modified || pre_size != lib.stamp.size)
            {
                (void) session.rollback();
                return imp_failed("symbol source changed after parsing: " +
                                  storage::path_to_utf8(path));
            }
        }
        storage::LibraryRepository lr(session);
        std::string lib_id = lib.lib_name;
        {
            core::LibraryMeta meta;
            meta.name = lib_id;
            meta.file_path = path;
            meta.component_library_id = comp_lib_id;
            meta.description = "Imported from " + path.filename().string();
            // 身份是来源路径：同一文件重复导入保留原 UUID，
            // 同名不同来源则各自成行
            auto lib_ins = lr.upsert_by_source_key(meta);
            if (!lib_ins)
            {
                kforge::util::log_error{}("Cannot register library {}: {}", path.string(),
                                          lib_ins.error().format_message());
                return imp_failed(lib_ins.error().format_message());
            }
            lib_id = lib_ins->id;
        }

        storage::SymbolRepository repo(session);
        // 库里已有行：更新时只写文件里有依据的字段，库内元数据（类型 ID 等）
        // 从旧行带回 —— 文件里根本没有这些信息，覆盖就等于丢数据
        auto existing_by_name = repo.import_identities_by_name(lib_id);
        if (!existing_by_name)
        {
            kforge::util::log_error{}("Cannot read library {}: {}", lib_id,
                                      existing_by_name.error().format_message());
            return imp_failed(existing_by_name.error().format_message());
        }

        for (std::size_t item_index = 0; item_index < lib.items.size(); ++item_index)
        {
            auto& sym = lib.items[item_index];
            // 决策来自最终 parsed source 的四个真实字段；没有决策时按 Unmatched 处理
            const classifier::Decision no_decision;
            const classifier::Decision& decision =
                item_index < lib.decisions.size() ? lib.decisions[item_index] : no_decision;
            count_decision(decided, sym, path.filename().string(), decision);

            sym.set_library_id(lib_id);
            if (sym.Kicad_Forge_ID().empty())
                sym.set_Kicad_Forge_ID(core::Symbol::compute_hash(sym));

            if (auto it = existing_by_name->find(sym.name()); it != existing_by_name->end())
            {
                // File changed since last import — refresh the existing row.
                // 文件里没有类型信息：库内已有的分类结果（含认不出的 ID）原样带回；
                // 只有原本就没有类型（NULL/空串）才采用配置候选。
                const auto& previous = it->second;
                sym.set_id(previous.id);
                // Version chain lives in the DB, not in whatever property the
                // source file happened to carry: seed the old fingerprint and
                // let the recomputation decide whether this edit changed identity.
                sym.set_Kicad_Forge_ID(previous.kf_id);
                sym.set_Pre_Kicad_Forge_ID(previous.pre_kf_id);
                sym.refresh_Kicad_Forge_ID();
                sym.component_type_id =
                    merge_component_type(previous.component_type_id, decision, /*new_row=*/false);
                if (sym.package_type_id.empty())
                    sym.package_type_id = previous.package_type_id;
                if (auto updated = repo.update(sym); !updated)
                {
                    kforge::util::log_error{}("Cannot update symbol {} in {}: {}", sym.name(),
                                              path.string(), updated.error().format_message());
                    return imp_failed(updated.error().format_message());
                }
                imported++;
                continue;
            }
            // 新行：Matched 候选才落类型，其余落 "Unknown" 占位（未分类）。
            // 类型唯一来源是配置（精确特例 → 配置正则），不按位号/名字猜。
            sym.component_type_id =
                merge_component_type(sym.component_type_id, decision, /*new_row=*/true);
            auto ins = repo.insert(sym);
            if (!ins)
            {
                kforge::util::log_error{}("Cannot insert symbol {} into {}: {}", sym.name(),
                                          path.string(), ins.error().format_message());
                return imp_failed(ins.error().format_message());
            }
            imported++;  // linking happens in Phase 4
        }

        // 开关只允许未锁定用户库写回；标准库始终只读。
        if (auto locked_result = source_is_locked(session, path, comp_lib_id); locked_result)
        {
            locked = *locked_result;
        }
        else
        {
            kforge::util::log_error{}("Lock check failed: {}",
                                      locked_result.error().format_message());
            return imp_failed(locked_result.error().format_message());
        }

        // 快照与符号行同一事务记账（A04）：全部 DML（库行、符号行、快照）完成后、COMMIT 前
        // 统一复核物理路径、原精度时间戳与完整流式摘要，拦截 DML 期间同戳同长替换。
        {
            snapshot_mtime = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::file_clock::to_sys(lib.stamp.modified).time_since_epoch())
                                 .count();
            const std::string utf8_path = storage::path_to_utf8(path);
            storage::ImportedFilesRepository ifr(session);
            if (auto snapshot = ifr.upsert(utf8_path, *snapshot_mtime); !snapshot)
            {
                kforge::util::log_error{}("Cannot record import snapshot for {}: {}",
                                          utf8_path, snapshot.error().format_message());
                return imp_failed(snapshot.error().format_message());
            }
        }
        {
            auto current = source_stamp(path, /*compute_digest=*/true);
            if (!current || !same_source_stamp(*current, lib.stamp))
            {
                (void) session.rollback();
                return imp_failed("symbol source changed before commit: " +
                                  storage::path_to_utf8(path));
            }
        }

        if (auto committed = session.commit(); !committed)
        {
            kforge::util::log_error{}("Cannot commit {}: {}", storage::path_to_utf8(path),
                                      committed.error().format_message());
            return imp_failed(committed.error().format_message());
        }
        // 提交成功才发布这次导入的决策计数与告警
        merge_counts(counts, decided);
    }  // 先释放 DbSession，再释放 file_lock，避免后续调用 apply 发生递归加锁

    // 提交成功后才公布内存快照：回滚过的文件下次必须重新导入
    if (snapshot_mtime)
    {
        std::lock_guard lock(mtimes_mtx_);
        file_mtimes_[storage::path_to_utf8(path)] = *snapshot_mtime;
    }

    if (write_kf_id_to_file_ && !locked && std::filesystem::exists(path))
    {
        std::unordered_map<std::string, std::string> name_to_kf;
        for (auto& s : lib.items)
        {
            auto kf = s.Kicad_Forge_ID();
            if (!kf.empty())
            {
                name_to_kf[s.name()] = kf;
            }
        }
        if (!name_to_kf.empty())
        {
            // 先在来源锁下读取并核对文件仍为本次导入的版本，再放开来源锁调用 apply（避免递归加锁）
            std::string original;
            bool still_matches = false;
            {
                auto read_lock = io::acquire_source_path_lock(lib.stamp.key);
                auto current = source_stamp(path, /*compute_digest=*/true);
                if (current && same_source_stamp(*current, lib.stamp))
                {
                    std::ifstream in(path, std::ios::binary);
                    if (in)
                    {
                        original.assign(std::istreambuf_iterator<char>(in), {});
                        still_matches = !in.bad() &&
                                        (lib.stamp.digest.empty() ||
                                         io::content_digest(original) == lib.stamp.digest);
                    }
                }
            }
            if (still_matches)
            {
                std::string patched = original;
                int changed = sexpr::patch_kf_id_content(patched, name_to_kf);
                if (changed > 0)
                {
                    const std::string patched_digest = io::content_digest(patched);
                    io::SourceMutationService mutations(*db_);
                    auto written = mutations.apply(
                        {io::FileChange{.path = path,
                                        .content = std::move(patched),
                                        .expected_digest = io::content_digest(original),
                                        .owner = comp_lib_id}},
                        [](storage::DbSession&) -> util::Result<void> { return {}; });
                    if (written)
                    {
                        // 文件已改写：快照刷新先复核磁盘内容仍等于刚写回的 patched_digest，
                        // 禁止把其他并发编辑的时间记给旧解析结果。
                        if (auto recorded = record_file(path, counts, patched_digest); !recorded)
                        {
                            kforge::util::log_error{}("Cannot refresh snapshot for {}: {}",
                                                      path.string(),
                                                      recorded.error().format_message());
                        }
                    }
                    else
                    {
                        kforge::util::log_error{}("KF ID write failed for {}: {}", path.string(),
                                                  written.error().format_message());
                    }
                }
            }
        }
    }

    return imported > 0 ? imp_added() : imp_skipped();
}

IMP_Result ImportPipeline::import_footprint(const std::string& path_str)
{
    fs::path path = storage::path_from_utf8(path_str);
    auto fp = parse_footprint_file(path);
    if (!fp) return imp_failed(fp.error().format_message());
    if (!*fp) return imp_skipped();

    std::vector<std::string> lock_keys;
    lock_keys.push_back((*fp)->stamp.key);
    for (const auto& cand : (*fp)->resolved_models)
    {
        if (cand.stamp && !cand.stamp->key.empty())
            lock_keys.push_back(cand.stamp->key);
    }
    auto file_locks = io::acquire_source_path_locks(lock_keys);

    auto borrowed = db_->borrow_writer();
    if (!borrowed)
    {
        return imp_failed(borrowed.error().format_message());
    }
    auto& session = *borrowed;
    if (auto begun = session.begin(); !begun)
    {
        return imp_failed(begun.error().format_message());
    }
    PendingPublish publish;
    auto result = write_footprint(session, path, **fp, publish, publish);
    if (result.is(ImportStatus::Failed))
    {
        (void) session.rollback();
        return result;  // publish 丢掉，不发布
    }
    if (auto committed = session.commit(); !committed)
    {
        return imp_failed(committed.error().format_message());  // publish 丢掉，不发布
    }
    publish_pending(std::move(publish));
    return result;
}

std::optional<ImportPipeline::FileIdentity> ImportPipeline::file_identity(const fs::path& path)
{
    if (path.empty())
        return std::nullopt;
#ifdef _WIN32
    HANDLE handle = CreateFileW(path.c_str(), 0,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (!ok)
        return std::nullopt;
    return FileIdentity{static_cast<std::uint64_t>(info.dwVolumeSerialNumber),
                        static_cast<std::uint64_t>(info.nFileIndexHigh),
                        static_cast<std::uint64_t>(info.nFileIndexLow)};
#else
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0)
        return std::nullopt;
    return FileIdentity{static_cast<std::uint64_t>(st.st_dev), 0,
                        static_cast<std::uint64_t>(st.st_ino)};
#endif
}

void ImportPipeline::ModelPool::seed_without_file_id(const std::string& utf8_path,
                                                     core::Model3D model)
{
    by_path.insert_or_assign(utf8_path, Entry{std::move(model), std::nullopt});
    file_id_index_ready = false;
}

void ImportPipeline::ModelPool::ensure_file_id_index() const
{
    if (file_id_index_ready)
        return;
    by_file_id.clear();
    for (const auto& [utf8_path, entry] : by_path)
    {
        if (!entry.file_id)
            entry.file_id = file_identity(entry.model.file_path());
        if (entry.file_id)
        {
            auto& keys = by_file_id[*entry.file_id];
            if (std::find(keys.begin(), keys.end(), utf8_path) == keys.end())
                keys.push_back(utf8_path);
        }
    }
    file_id_index_ready = true;
}

void ImportPipeline::ModelPool::upsert(const std::string& utf8_path, core::Model3D model,
                                       std::optional<FileIdentity> precomputed_id)
{
    if (!precomputed_id)
        precomputed_id = file_identity(model.file_path());
    by_path.insert_or_assign(utf8_path, Entry{std::move(model), precomputed_id});
    if (file_id_index_ready && precomputed_id)
    {
        auto& keys = by_file_id[*precomputed_id];
        if (std::find(keys.begin(), keys.end(), utf8_path) == keys.end())
            keys.push_back(utf8_path);
    }
}

util::Result<const core::Model3D*> ImportPipeline::lookup_model(
    const fs::path& path, const std::string& exact_utf8,
    const std::optional<FileIdentity>& precomputed_id, const PendingPublish* local,
    const PendingPublish* batch)
{
    if (!models_pool_.by_path.empty())
        models_pool_.ensure_file_id_index();

    const std::optional<FileIdentity> fid =
        precomputed_id ? precomputed_id : file_identity(path);

    std::vector<const core::Model3D*> matches;
    std::unordered_set<std::string> seen_ids;

    auto add_candidate = [&](const core::Model3D& model, bool exact_match)
    {
        if (seen_ids.contains(model.id()))
            return;
        if (!exact_match)
        {
            std::error_code ec;
            const bool eq = fs::equivalent(model.file_path(), path, ec);
            if (ec || !eq)
                return;
        }
        seen_ids.insert(model.id());
        matches.push_back(&model);
    };

    auto collect_from = [&](const ModelPool& pool)
    {
        if (!pool.by_path.empty())
            pool.ensure_file_id_index();
        if (auto it = pool.by_path.find(exact_utf8); it != pool.by_path.end())
            add_candidate(it->second.model, true);
        if (fid)
        {
            if (auto fit = pool.by_file_id.find(*fid); fit != pool.by_file_id.end())
            {
                for (const auto& k : fit->second)
                {
                    if (auto mit = pool.by_path.find(k); mit != pool.by_path.end())
                        add_candidate(mit->second.model, k == exact_utf8);
                }
            }
        }
    };

    if (local)
        collect_from(local->models);
    if (batch)
        collect_from(batch->models);
    collect_from(models_pool_);

    if (matches.size() > 1)
    {
        return std::unexpected(util::Error::make<util::Error::Kind::ValidationError>(
            "3D model path is ambiguous (" + std::to_string(matches.size()) +
            " registered UUIDs refer to the same physical file): " + exact_utf8));
    }
    if (matches.size() == 1)
        return matches.front();
    return nullptr;
}

void ImportPipeline::merge_publish(PendingPublish& target, PendingPublish&& from)
{
    for (auto& [key, fp] : from.footprints)
        target.footprints.insert_or_assign(key, std::move(fp));
    for (auto& [key, entry] : from.models.by_path)
        target.models.upsert(key, std::move(entry.model), entry.file_id);
    for (auto& [key, mtime] : from.mtimes)
        target.mtimes.insert_or_assign(key, mtime);
    target.models_imported += from.models_imported;
}

/// 提交成功之后才把批内的内存状态写进成员池：失败/回滚过的文件与 mtime
/// 不会留在内存里，下一次执行仍会重新导入。
void ImportPipeline::publish_pending(PendingPublish&& pending)
{
    for (auto& [key, fp] : pending.footprints)
        fp_by_source_.insert_or_assign(key, std::move(fp));
    for (auto& [key, entry] : pending.models.by_path)
    {
        imported_model_ids_.insert(entry.model.id());
        models_pool_.upsert(key, std::move(entry.model), entry.file_id);
    }
    // 由封装引用新建的模型条数只在这里计入：COMMIT 之前它不属于任何真实行
    model_ref_imported_ += pending.models_imported;
    if (!pending.mtimes.empty())
    {
        std::lock_guard lock(mtimes_mtx_);
        for (auto& [key, mtime] : pending.mtimes)
            file_mtimes_.insert_or_assign(key, mtime);
    }
}

util::Result<std::optional<ImportPipeline::ParsedFootprint>> ImportPipeline::parse_footprint_file(const fs::path& path)
{
    const std::string lock_key = storage::source_key(path);
    if (lock_key.empty())
        return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
            "cannot normalize import source: " + storage::path_to_utf8(path)));
    auto file_lock = io::acquire_source_path_lock(lock_key);

    // Per-file mtime snapshot — skip parsing entirely when unchanged
    if (file_unchanged(path))
    {
        return std::nullopt;
    }

    auto stamp = source_stamp(path, /*compute_digest=*/true);
    if (!stamp) return std::unexpected(stamp.error());
    auto result = parser::FootprintParser::parse_import(path);
    file_lock.unlock();
    if (!result)
    {
        return std::unexpected(result.error());  // not recorded — retried next run
    }
    std::vector<ResolvedModelCandidate> resolved_models;
    resolved_models.reserve(result->models_3d().size());
    for (const auto& m : result->models_3d())
    {
        if (m.path.empty())
            continue;
        auto resolved = resolve_model_path(m.path, path.parent_path());
        if (resolved.empty())
        {
            resolved_models.push_back(ResolvedModelCandidate{m.path, {}, std::nullopt});
            continue;
        }
        const std::string model_key = storage::source_key(resolved);
        if (model_key.empty())
            return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
                "cannot normalize resolved 3D model path: " + storage::path_to_utf8(resolved)));
        auto model_lock = io::acquire_source_path_lock(model_key);
        auto mstamp = source_stamp(resolved, /*compute_digest=*/true);
        model_lock.unlock();
        if (!mstamp)
            return std::unexpected(mstamp.error());
        resolved_models.push_back(
            ResolvedModelCandidate{m.path, std::move(resolved), std::move(*mstamp)});
    }
    return ParsedFootprint{std::move(*result), std::move(*stamp), std::move(resolved_models)};
}

struct ImportPipeline::FootprintWriteRepos
{
    storage::FootprintRepository footprints;
    storage::RelationshipRepository relationships;
    storage::Model3DRepository models;
    storage::ImportedFilesRepository imported_files;

    explicit FootprintWriteRepos(storage::DbSession& session)
        : footprints(session), relationships(session), models(session), imported_files(session)
    {
    }
};

util::Result<void> ImportPipeline::verify_released_footprint(const ReleasedFootprintCheck& check,
                                                             const PendingPublish* local,
                                                             const PendingPublish* batch)
{
    auto current_fp = source_stamp(check.path, /*compute_digest=*/true);
    if (!current_fp || !same_source_stamp(*current_fp, check.stamp))
    {
        return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
            "footprint source changed before commit: " + check.utf8));
    }
    for (const auto& mc : check.models)
    {
        const auto now_resolved = resolve_model_path(mc.raw_ref, check.path.parent_path());
        if (!mc.stamp)
        {
            if (!now_resolved.empty())
            {
                return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
                    "3D model candidate appeared before commit: " + mc.raw_ref));
            }
            continue;
        }
        if (now_resolved.empty() || storage::existing_source_key(now_resolved) != mc.stamp->key)
        {
            return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
                "3D model candidate changed before commit: " + mc.raw_ref));
        }
        auto now_stamp = source_stamp(mc.resolved_path, /*compute_digest=*/true);
        const auto now_fid = file_identity(mc.resolved_path);
        if (!now_stamp || !same_source_stamp(*now_stamp, *mc.stamp) || !now_fid ||
            now_fid != mc.identity)
        {
            return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
                "3D model source changed before commit: " +
                storage::path_to_utf8(mc.resolved_path)));
        }
        const std::string resolved_utf8 = storage::path_to_utf8(mc.resolved_path);
        // 复用已登记路径 A 时，验证 A 仍与引用路径 B 指向同一物理文件（防 A 换成无关文件导致错链）
        if (mc.expected_stored_utf8 != resolved_utf8)
        {
            std::error_code eq_ec;
            const bool still_eq =
                fs::equivalent(mc.expected_stored_path, mc.resolved_path, eq_ec);
            if (eq_ec || !still_eq || file_identity(mc.expected_stored_path) != mc.identity)
            {
                return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
                    "3D model alias target changed before commit: " + resolved_utf8));
            }
        }
        // 在已刷新的全局池 + 批内池上复核唯一 UUID 与存储路径（防反向重定向建双 UUID 或错链）
        auto recheck = lookup_model(mc.resolved_path, resolved_utf8, now_fid, local, batch);
        if (!recheck || *recheck == nullptr || (*recheck)->id() != mc.expected_model_id ||
            storage::path_to_utf8((*recheck)->file_path()) != mc.expected_stored_utf8)
        {
            return std::unexpected(
                recheck ? util::Error::make<util::Error::Kind::ValidationError>(
                              "3D model alias/UUID drifted before commit: " + resolved_utf8)
                        : recheck.error());
        }
    }
    return {};
}

IMP_Result ImportPipeline::write_footprint(storage::DbSession& session, const fs::path& path,
                                           const ParsedFootprint& parsed, PendingPublish& batch,
                                           PendingPublish& local, FootprintWriteRepos* shared_repos,
                                           bool verify_post_dml,
                                           ReleasedFootprintCheck* check_out)
{
    std::optional<FootprintWriteRepos> owned_repos;
    if (shared_repos == nullptr)
    {
        owned_repos.emplace(session);
        shared_repos = &*owned_repos;
    }
    auto& repo = shared_repos->footprints;
    auto& rr = shared_repos->relationships;
    auto& mrepo = shared_repos->models;
    auto& ifr = shared_repos->imported_files;

    // 写前轻量元数据预检；完整内容摘要与 3D 候选优先级复核在全部 DML（含快照）之后、
    // 保存点释放/提交之前统一执行，关闭 DML 期间的同戳同长替换窗口。
    {
        std::error_code ec;
        const auto pre_mtime = fs::last_write_time(path, ec);
        const auto pre_size = ec ? std::uintmax_t{0} : fs::file_size(path, ec);
        if (ec || pre_mtime != parsed.stamp.modified || pre_size != parsed.stamp.size)
            return imp_failed("footprint source changed after parsing: " +
                              storage::path_to_utf8(path));
    }
    core::Footprint fp = parsed.footprint;  // mutable copy for id assignment
    const std::string fp_path_utf8 = storage::path_to_utf8(path);
    fp.set_library_path(fp_path_utf8);
    // 来源身份：规范路径 + .pretty 库名（同名不同目录靠它区分）
    fp.set_source_key(parsed.stamp.key);
    if (fp.footprint_lib_name().empty() && has_library_extension(path.parent_path(), ".pretty"))
    {
        fp.set_footprint_lib_name(storage::path_to_utf8(path.parent_path().stem()));
    }
    std::string fp_id;
    // 先看本文件尚未 RELEASE 的新值，再看批内已成功释放的，最后看已提交的内存池；
    // 回滚掉的文件留下的值不在任何一层里，后续文件不会误用。
    const core::Footprint* existing = nullptr;
    if (!fp.source_key().empty())
    {
        if (auto it = local.footprints.find(fp.source_key()); it != local.footprints.end())
            existing = &it->second;
        else if (auto it = batch.footprints.find(fp.source_key()); it != batch.footprints.end())
            existing = &it->second;
        else if (auto it = fp_by_source_.find(fp.source_key()); it != fp_by_source_.end())
            existing = &it->second;
    }
    if (existing != nullptr)
    {
        // File changed since last import — refresh the existing row
        fp.set_id(existing->id());
        // 文件里没有类型信息：旧行的分类结果原样带回
        if (fp.package_type_id.empty())
            fp.package_type_id = existing->package_type_id;
        if (auto updated = repo.update(fp); !updated)
        {
            return imp_failed("Update footprint failed: " + updated.error().format_message());
        }
        fp_id = existing->id();

        // Clear old model links — the refs may have changed
        auto olds = rr.find_models_for_footprint(fp_id);
        if (!olds)
        {
            return imp_failed("Read old 3D model links failed for "
                              + path.filename().string() + ": "
                              + olds.error().format_message());
        }
        for (auto& mid : *olds)
        {
            if (auto unlinked = rr.unlink_footprint_model(fp_id, mid); !unlinked)
            {
                return imp_failed("Unlink old 3D model failed for "
                                  + path.filename().string() + ": "
                                  + unlinked.error().format_message());
            }
        }
        local.footprints.insert_or_assign(fp.source_key(), fp);  // 参考引用下面还要用
    }
    else
    {
        auto ins = repo.insert(fp);
        if (!ins)
        {
            return imp_failed("Insert footprint failed: " + ins.error().format_message());
        }
        fp_id = ins->id();
        if (!ins->source_key().empty())
        {
            local.footprints.insert_or_assign(ins->source_key(), *ins);
        }
    }
    auto logger = spdlog::default_logger();
    if (logger && logger->should_log(spdlog::level::trace))
        logger->trace("FP: {} -> {}", path.filename().string(), fp.name());

    // Link 3D models: 固定首次解析并已加来源锁的候选；写入前先做轻量预检，
    // 全部 DML（封装、模型、关联、快照）完成后由 verify_released_footprint 统一复核摘要、优先级与别名唯一性。
    int model_refs = 0;
    int model_linked = 0;
    ReleasedFootprintCheck fp_check{path, fp_path_utf8, parsed.stamp, {}};
    fp_check.models.reserve(parsed.resolved_models.size());
    for (std::size_t cand_idx = 0; cand_idx < parsed.resolved_models.size(); ++cand_idx)
    {
        const auto& cand = parsed.resolved_models[cand_idx];
        model_refs++;
        if (!cand.stamp)
        {
            fp_check.models.push_back(ReleasedFootprintModelCheck{
                cand.raw_ref, cand.resolved_path, std::nullopt, std::nullopt, {}, {}, {}});
            continue;  // 本地不存在的引用在 COMMIT 前统一复核是否出现新候选
        }
        std::error_code pre_ec;
        const auto pre_mtime = fs::last_write_time(cand.resolved_path, pre_ec);
        const auto pre_size = pre_ec ? std::uintmax_t{0} : fs::file_size(cand.resolved_path, pre_ec);
        if (pre_ec || pre_mtime != cand.stamp->modified || pre_size != cand.stamp->size)
        {
            return imp_failed("3D model source changed after parsing: " +
                              storage::path_to_utf8(cand.resolved_path));
        }

        const fs::path& resolved = cand.resolved_path;
        const std::string resolved_utf8 = storage::path_to_utf8(resolved);
        const auto resolved_fid = file_identity(resolved);
        if (!resolved_fid)
        {
            return imp_failed("Cannot identify 3D model: " + resolved_utf8);
        }
        std::string model_id;
        fs::path stored_path = resolved;
        std::string stored_utf8 = resolved_utf8;
        auto known_lookup = lookup_model(resolved, resolved_utf8, resolved_fid, &local, &batch);
        if (!known_lookup)
        {
            return imp_failed("Resolve 3D model failed for " +
                              storage::path_to_utf8(resolved.filename()) + ": " +
                              known_lookup.error().format_message());
        }
        const core::Model3D* known_model = *known_lookup;
        if (known_model != nullptr)
        {
            model_id = known_model->id();
            stored_path = known_model->file_path();
            stored_utf8 = storage::path_to_utf8(stored_path);
        }
        else
        {
            core::Model3D nm;
            nm.set_file_path(resolved);
            nm.set_format(sexpr::model_format_of(storage::path_to_utf8(resolved.extension())));
            nm.set_description(storage::path_to_utf8(resolved.stem()));
            nm.set_source("footprint_ref");
            auto nins = mrepo.insert(nm);
            if (!nins)
            {
                return imp_failed("Insert 3D model failed for " +
                                  storage::path_to_utf8(resolved.filename()) + ": " +
                                  nins.error().format_message());
            }
            model_id = nins->id();
            // 计数挂在局部发布上：只有包含它的 COMMIT 真的成功才算已导入
            local.models_imported++;
            const auto model_seconds = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::file_clock::to_sys(cand.stamp->modified).time_since_epoch()).count();
            if (auto recorded = ifr.upsert(resolved_utf8, model_seconds); !recorded)
            {
                return imp_failed("Record 3D model snapshot failed for " +
                                  storage::path_to_utf8(resolved.filename()) + ": " +
                                  recorded.error().format_message());
            }
            local.mtimes.insert_or_assign(resolved_utf8, model_seconds);
            local.models.upsert(resolved_utf8, *nins, resolved_fid);  // 扫描阶段据此跳过
        }
        if (!model_id.empty())
        {
            auto linked = rr.link_footprint_to_model(fp_id, model_id, "explicit");
            if (!linked)
            {
                return imp_failed("Link 3D model failed for " +
                                  storage::path_to_utf8(resolved.filename())
                                  + ": " + linked.error().format_message());
            }
            model_linked++;
        }
        fp_check.models.push_back(ReleasedFootprintModelCheck{
            cand.raw_ref, resolved, cand.stamp, resolved_fid, model_id, stored_utf8, stored_path});
    }
    if (model_refs > 0 && logger && logger->should_log(spdlog::level::trace))
    {
        logger->trace("FP 3D: {} refs, {} linked for {}", model_refs, model_linked, fp.name());
    }
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::file_clock::to_sys(parsed.stamp.modified).time_since_epoch()).count();
    if (auto recorded = ifr.upsert(fp_path_utf8, seconds); !recorded)
    {
        return imp_failed("Record footprint snapshot failed for " +
                          storage::path_to_utf8(path.filename())
                          + ": " + recorded.error().format_message());
    }
    local.mtimes.insert_or_assign(fp_path_utf8, seconds);

    if (verify_post_dml)
    {
        if (!fp_check.models.empty())
        {
            models_pool_.invalidate_file_id_index();
            local.models.invalidate_file_id_index();
            batch.models.invalidate_file_id_index();
        }
        if (auto verified = verify_released_footprint(fp_check, &local, &batch); !verified)
            return imp_failed(verified.error().format_message());
    }
    if (check_out != nullptr)
        *check_out = std::move(fp_check);
    return imp_added();
}

ImportPipeline::ImportDirResult ImportPipeline::import_directory(
    const std::string& dir_str, const std::string& comp_lib_id,
    const classifier::MatchingSnapshot* snapshot)
{
    ImportCounts counts;
    auto source = validate_library_source_path(dir_str, LibrarySourceKind::Symbols);
    if (!source)
    {
        report_error(counts, source.error().format_message());
        return ImportDirResult::err(ImportStatus::Failed, counts);
    }

    // Collect files (UTF-8 strings so non-ASCII paths survive round-trips on Windows)
    std::vector<std::string> sym_files;
    std::vector<std::string> mod_files;
    std::vector<std::string> pretty_dirs;
    auto scan_directory = [&](const fs::path& directory, auto&& consume,
                              bool defer_pretty = false)
    {
        int scanned = 0;
        report_progress("scanning", 0, 0);
        std::error_code error;
        auto scan_error = [&]
        {
            const auto encoded = directory.u8string();
            report_error(counts, "cannot scan import directory (filesystem error "
                                     + std::to_string(error.value()) + "): "
                                     + std::string(encoded.begin(), encoded.end()));
            return false;
        };
        fs::recursive_directory_iterator cursor(directory, error), end;
        // 初始化失败直接变成 end，不能把错误检查只放在循环体内。
        if (error) return scan_error();
        while (cursor != end && !cancelled())
        {
            const auto& entry = *cursor;
            const auto status = entry.symlink_status(error);
            if (error)
            {
                // 并发编辑会创建并删除同目录 .tmp/.bak 临时文件；仅该条目消失时跳过，不中断整目录扫描
                if (error == std::errc::no_such_file_or_directory)
                {
                    error.clear();
                    cursor.increment(error);
                    if (error) return scan_error();
                    continue;
                }
                return scan_error();
            }
            // 不跟随链接；.pretty 在独立批次里扫描，父扫描不再遍历其子树。
            const bool is_directory = fs::is_directory(status);
            const bool is_regular = fs::is_regular_file(status);
            if (defer_pretty && is_directory && has_library_extension(entry.path(), ".pretty"))
                cursor.disable_recursion_pending();
            consume(entry, is_directory, is_regular);
            if (is_regular) report_progress("scanning", ++scanned, 0);
            cursor.increment(error);
            if (error) return scan_error();
        }
        return true;
    };
    if (source->single_file)
    {
        sym_files.push_back(storage::path_to_utf8(source->path));
        report_progress("scanning", 1, 0);
    }
    else if (!scan_directory(source->path, [&](const fs::directory_entry& entry,
                                               bool is_directory, bool is_regular)
    {
        if (is_directory && has_library_extension(entry.path(), ".pretty"))
        {
            pretty_dirs.push_back(storage::path_to_utf8(entry.path()));
        }
        else if (is_regular)
        {
            if (has_library_extension(entry.path(), ".kicad_sym"))
            {
                sym_files.push_back(storage::path_to_utf8(entry.path()));
            }
            else if (has_library_extension(entry.path(), ".kicad_mod"))
            {
                mod_files.push_back(storage::path_to_utf8(entry.path()));
            }
        }
    }, true))
    {
        return ImportDirResult::err(ImportStatus::Failed, counts);
    }

    // Symbols: bounded parallel parse (pure CPU, no DB access), then serial
    // transactional writes on the single connection — never touch sqlite3*
    // from more than one thread at a time
    if (!sym_files.empty())
    {
        const int total = static_cast<int>(sym_files.size());
        int parsed_files = 0;
        report_progress("symbols_parse", 0, total);
        const unsigned n_threads =
            std::min(std::max(1u, std::thread::hardware_concurrency()), 16u);
        std::vector<ParsedSymbolLib> parsed_libs;
        std::mutex parsed_mtx;
        for (size_t i = 0; i < sym_files.size() && !cancelled(); i += n_threads)
        {
            size_t end = std::min(i + n_threads, sym_files.size());
            std::vector<std::future<void>> futures;
            futures.reserve(end - i);
            for (size_t j = i; j < end; ++j)
            {
                futures.push_back(std::async(
                    std::launch::async,
                    [this, &parsed_libs, &parsed_mtx, &counts, &f = sym_files[j], snapshot]()
                    {
                        auto parsed = parse_symbol_library(f);
                        if (parsed && *parsed)
                        {
                            auto& lib = **parsed;
                            // 决策在取得 DbSession 之前算：快照不可变，各次 evaluate
                            // 有独立 scratch/预算，可以在工作线程里并行求值
                            if (snapshot != nullptr)
                            {
                                classifier::RegexSession regex;
                                lib.decisions.reserve(lib.items.size());
                                for (const auto& item : lib.items)
                                    lib.decisions.push_back(
                                        snapshot->evaluate(
                                            classifier::MatchSample::from_symbol(item), regex));
                            }
                            std::lock_guard lock(parsed_mtx);
                            parsed_libs.push_back(std::move(lib));
                        }
                        else
                        {
                            std::lock_guard lock(parsed_mtx);
                            if (parsed) counts.skipped++;
                            else
                            {
                                counts.failed_files++;
                                report_error(counts, "symbol library " + fs::path(f).filename().string()
                                                     + ": " + parsed.error().format_message());
                            }
                        }
                    }));
            }
            for (auto& fut : futures)
            {
                fut.get();
                report_progress("symbols_parse", ++parsed_files, total);
            }
        }

        int processed = 0;
        report_progress("symbols_import", 0, total);
        // 未变化和解析失败的文件都已处理，但只有未变化的文件计入 skipped。
        const int skipped_files = parsed_files - static_cast<int>(parsed_libs.size());
        for (int i = 0; i < skipped_files; ++i)
            report_progress("symbols_import", ++processed, total);
        for (auto& lib : parsed_libs)
        {
            if (cancelled())
            {
                break;
            }
            const std::string where = lib.path.filename().string();
            auto written = write_symbol_library(lib, comp_lib_id, snapshot, counts);
            if (written.is(ImportStatus::Added))
            {
                counts.symbols++;
            }
            else if (written.is(ImportStatus::Failed))
            {
                // imp_failed 不是 skipped：整个库事务已回滚，错误必须带出去
                counts.failed_files++;
                report_error(counts, "symbol library " + where + ": " + written.info);
            }
            else
            {
                counts.skipped++;
            }
            report_progress("symbols_import", ++processed, total);
        }
    }

    // Footprints: bounded parallel parse (no DB access), then serial transactional
    // write — one BEGIN/COMMIT per directory instead of per-file commits
    auto import_fp_files = [this](const std::vector<std::string>& files) -> ImportCounts
    {
        if (files.empty())
            return {};
        const int total = static_cast<int>(files.size());
        int processed = 0;
        int parsed_files = 0;
        report_progress("footprints_parse", 0, total);
        auto advance = [&] { report_progress("footprints", ++processed, total); };
        struct Pending
        {
            fs::path path;
            ParsedFootprint fp;
        };
        std::vector<Pending> pending;
        ImportCounts local;
        std::mutex pending_mtx;
        std::atomic<std::size_t> next_file{0};
        const std::size_t worker_count = std::min(files.size(), static_cast<std::size_t>(
            std::min(std::max(1u, std::thread::hardware_concurrency()), 16u)));
        std::vector<std::future<void>> futures;
        futures.reserve(worker_count);
        for (std::size_t worker = 0; worker < worker_count; ++worker)
        {
            futures.push_back(std::async(std::launch::async,
                                         [this, &files, &next_file, &pending, &pending_mtx,
                                          &parsed_files, &local, total]()
                                         {
                                             while (!cancelled())
                                             {
                                                 const auto index = next_file.fetch_add(1);
                                                 if (index >= files.size() || cancelled()) break;
                                                 const auto& file = files[index];
                                                 const fs::path file_path = storage::path_from_utf8(file);
                                                 auto fp = parse_footprint_file(file_path);
                                                 std::lock_guard lock(pending_mtx);
                                                 if (fp && *fp)
                                                     pending.push_back({file_path, std::move(**fp)});
                                                 else if (fp) local.skipped++;
                                                 else
                                                 {
                                                     local.failed_files++;
                                                     report_error(local, "footprint "
                                                         + storage::path_to_utf8(file_path.filename()) + ": "
                                                         + fp.error().format_message());
                                                 }
                                                 // 完成即发布，且回调串行：取消可阻止工作者
                                                 // 继续领取文件，也不要求回调自己实现线程保护。
                                                 report_progress("footprints_parse", ++parsed_files, total);
                                             }
                                         }));
        }
        for (auto& fut : futures)
        {
            fut.get();
        }

        int added = 0;
        report_progress("footprints", 0, total);
        // 取消后没有领取的来源没有执行过，不能计入 skipped 或完成进度。
        const int skipped_files = parsed_files - static_cast<int>(pending.size());
        for (int i = 0; i < skipped_files; ++i)
            advance();
        if (cancelled()) return local;
        if (!pending.empty())
        {
            // 批量写按本批所有来源路径（含已固定的 3D 模型候选）排序去重后一次取锁，再借 writer；禁止在 writer 内逐个等锁
            std::vector<std::string> batch_keys;
            batch_keys.reserve(pending.size());
            for (const auto& p : pending)
            {
                batch_keys.push_back(p.fp.stamp.key);
                for (const auto& cand : p.fp.resolved_models)
                {
                    if (cand.stamp && !cand.stamp->key.empty())
                        batch_keys.push_back(cand.stamp->key);
                }
            }
            auto batch_locks = io::acquire_source_path_locks(batch_keys);

            auto borrowed = db_->borrow_writer();
            if (!borrowed)
            {
                kforge::util::log_error{}("FP import: {}", borrowed.error().format_message());
                local.failed_files += pending.size();
                report_error(local, "footprint import: " + borrowed.error().format_message());
                return local;
            }
            auto& session = *borrowed;
            auto begun = session.begin();
            if (!begun)
            {
                kforge::util::log_error{}("FP import: {}", begun.error().format_message());
                local.failed_files += pending.size();
                report_error(local, "footprint import: " + begun.error().format_message());
                return local;
            }
            // 批级暂存：只有各文件自己的 SAVEPOINT RELEASE 成功才合进来；外层
            // COMMIT 成功之前不写任何成员池/计数（publish_pending 才公开）。
            models_pool_.invalidate_file_id_index();
            FootprintWriteRepos batch_repos(session);
            PendingPublish publish;
            std::vector<ReleasedFootprintCheck> released_fp_checks;
            released_fp_checks.reserve(pending.size());
            bool any_model_refs = false;
            int failed_files = 0;
            bool abort_batch = false;
            std::string abort_reason;
            for (auto& p : pending)
            {
                if (cancelled())
                {
                    break;
                }
                // 每个文件一个 SQLite 官方 SAVEPOINT：单文件失败只回滚它自己的写入，
                // 不是自研事务框架，也不拷贝整批 map 去伪造回滚
                if (auto sp = exec_control(session.handle(), "SAVEPOINT kforge_fp_file"); !sp)
                {
                    advance();
                    abort_batch = true;
                    abort_reason = sp.error().format_message();
                    break;
                }
                PendingPublish file_publish;
                ReleasedFootprintCheck fp_check;
                auto written = write_footprint(session, p.path, p.fp, publish, file_publish,
                                               &batch_repos, /*verify_post_dml=*/false, &fp_check);
                if (written.is(ImportStatus::Added))
                {
                    if (!session.transaction_active())
                    {
                        advance();
                        abort_batch = true;
                        abort_reason = "transaction was automatically rolled back by SQLite";
                        break;
                    }
                    if (auto released =
                            exec_control(session.handle(), "RELEASE SAVEPOINT kforge_fp_file");
                        !released)
                    {
                        advance();
                        abort_batch = true;
                        abort_reason = released.error().format_message();
                        break;
                    }
                    merge_publish(publish, std::move(file_publish));
                    if (!fp_check.models.empty())
                        any_model_refs = true;
                    released_fp_checks.push_back(std::move(fp_check));
                    added++;
                    advance();
                    continue;
                }
                // 这一条写入失败：原子写原因先入账（后面的控制失败不能把它挤掉），
                // D6：先核对事务仍活动才操作保存点；已自动回滚时立即停批不再操作保存点
                failed_files++;
                report_error(local,
                             "footprint " + p.path.filename().string() + ": " + written.info);
                advance();
                if (!session.transaction_active())
                {
                    abort_batch = true;
                    abort_reason = "transaction was automatically rolled back by SQLite";
                    break;
                }
                if (auto rolled =
                        exec_control(session.handle(), "ROLLBACK TO SAVEPOINT kforge_fp_file");
                    !rolled)
                {
                    abort_batch = true;
                    abort_reason = rolled.error().format_message();
                    break;
                }
                if (!session.transaction_active())
                {
                    abort_batch = true;
                    abort_reason = "transaction was automatically rolled back by SQLite";
                    break;
                }
                if (auto released =
                        exec_control(session.handle(), "RELEASE SAVEPOINT kforge_fp_file");
                    !released)
                {
                    abort_batch = true;
                    abort_reason = released.error().format_message();
                    break;
                }
            }
            if (abort_batch)
            {
                // 事务已经不可继续：整批回滚，所有待发布行/counts/maps 一起丢弃，
                // 并按「这批里有几个文件没有提交」如实报告
                added = 0;
                local.failed_files = pending.size();
                // 第二事件：原 SAVEPOINT 控制的 abort_reason 照实报告
                report_error(local, "footprint import rolled back: " + abort_reason);
                // 第三事件：外层 ROLLBACK 的控制失败单独成事件，真实 DbError
                // 不与 abort_reason 拼接、不假加 failed_files
                if (auto rolled = session.rollback(); !rolled)
                {
                    report_error(local, "footprint import ROLLBACK: "
                                            + rolled.error().format_message());
                }
                return local;
            }
            if (cancelled())
            {
                local.failed_files += failed_files;
                if (auto rolled = session.rollback(); !rolled)
                    report_error(local, "footprint import ROLLBACK: " + rolled.error().format_message());
                return local;
            }
            if (added > 0)
            {
                // 外层 COMMIT 前统一刷新全局池与批内池物理索引，并逐项重验整批已 RELEASE 的封装与引用模型
                // （覆盖 DML 期间、进度回调至 COMMIT 之间的同戳同长替换、高优先级候选与硬链接重定向，P0 ①/③）
                if (any_model_refs)
                {
                    models_pool_.invalidate_file_id_index();
                    publish.models.invalidate_file_id_index();
                }
                std::string drift_reason;
                for (const auto& rel : released_fp_checks)
                {
                    if (cancelled())
                    {
                        local.failed_files += failed_files;
                        if (auto rolled = session.rollback(); !rolled)
                            report_error(local, "footprint import ROLLBACK: " +
                                                    rolled.error().format_message());
                        return local;
                    }
                    if (auto verified = verify_released_footprint(rel, nullptr, &publish);
                        !verified)
                    {
                        drift_reason = verified.error().format_message();
                        break;
                    }
                }
                if (!drift_reason.empty())
                {
                    local.failed_files += added + static_cast<std::uint64_t>(failed_files);
                    added = 0;
                    report_error(local, "footprint import rolled back: " + drift_reason);
                    if (auto rolled = session.rollback(); !rolled)
                        report_error(local, "footprint import ROLLBACK: " +
                                                rolled.error().format_message());
                    return local;
                }
                if (cancelled())
                {
                    local.failed_files += failed_files;
                    if (auto rolled = session.rollback(); !rolled)
                        report_error(local, "footprint import ROLLBACK: " +
                                                rolled.error().format_message());
                    return local;
                }
            }
            if (auto committed = session.commit(); !committed)
            {
                // 整批回滚：先前计数的 added 一条都不能算，内存快照也不发布。
                // 一个 COMMIT 错误事件 + N 个没有提交的失败文件
                kforge::util::log_error{}("FP import: {}", committed.error().format_message());
                local.failed_files += added + static_cast<std::uint64_t>(failed_files);
                added = 0;
                report_error(local, "footprint import commit: "
                                        + committed.error().format_message());
            }
            else
            {
                publish_pending(std::move(publish));
                // 部分文件 SAVEPOINT 回滚但整批已提交：失败文件数照实发布，
                // 不因为 COMMIT 成功就把它们抹掉
                local.failed_files += failed_files;
            }
        }
        local.footprints = added;
        return local;
    };

    for (auto& pd : pretty_dirs)
    {
        std::vector<std::string> files;
        if (!scan_directory(storage::path_from_utf8(pd), [&](const fs::directory_entry& entry,
                                               bool, bool is_regular)
        {
            if (is_regular && has_library_extension(entry.path(), ".kicad_mod"))
            {
                files.push_back(storage::path_to_utf8(entry.path()));
            }
        }))
        {
            return ImportDirResult::err(ImportStatus::Failed, counts);
        }
        auto local = import_fp_files(files);
        merge_counts(counts, local);
        kforge::util::log_info{}("FP DIR: {} -> {} footprints", pd, local.footprints);
    }
    {
        auto local = import_fp_files(mod_files);
        merge_counts(counts, local);
    }

    kforge::util::log_info{}("DIR SCAN: {} -> {} symbols, {} footprints, {} skipped", dir_str,
                             counts.symbols, counts.footprints, counts.skipped);
    return ImportDirResult{ImportStatus::Added, counts};
}

ImportPipeline::ModelScanReport ImportPipeline::scan_3d_models(const std::string& dir_str)
{
    ModelScanReport report;
    auto source = validate_library_source_path(dir_str, LibrarySourceKind::Models);
    if (!source)
    {
        // 配置好的模型根不存在是真实错误，但目录不是来源文件：只记 1 个错误事件，
        // 不计入 failed_files（failed_files 只数没有提交的来源文件）
        report_error(report.counts, source.error().format_message());
        return report;
    }

    // 先规范化根目录一次，再扫描真实模型文件并公布总量；扫描期间不持数据库锁。
    std::error_code root_ec;
    auto root_canon = fs::weakly_canonical(source->path, root_ec);
    const fs::path scan_root = root_ec ? source->path : root_canon;

    std::vector<fs::path> files;
    int scanned = 0;
    report_progress("scanning", 0, 0);
    std::error_code scan_error;
    fs::recursive_directory_iterator cursor(scan_root, scan_error), end;
    while (!scan_error && cursor != end && !cancelled())
    {
        const auto& entry = *cursor;
        const auto status = entry.symlink_status(scan_error);
        if (scan_error)
        {
            if (scan_error == std::errc::no_such_file_or_directory)
            {
                scan_error.clear();
                cursor.increment(scan_error);
                continue;
            }
            break;
        }
        if (fs::is_regular_file(status))
        {
            if (!sexpr::model_format_of(storage::path_to_utf8(entry.path().extension())).empty())
                files.push_back(entry.path());
            report_progress("scanning", ++scanned, 0);
        }
        cursor.increment(scan_error);
    }
    // 已扫描到的文件仍可继续处理；错误与此前已提交阶段的计数一起返回。
    if (scan_error)
        report_error(report.counts, "cannot scan 3D model directory (filesystem error "
                                       + std::to_string(scan_error.value()) + "): " + dir_str);
    const int total = static_cast<int>(files.size());
    int processed = 0;
    report_progress("models", 0, total);
    auto advance = [&] { report_progress("models", ++processed, total); };

    auto canonical_lock_key = [](const fs::path& canonical_path) -> std::string
    {
        const auto u8 = canonical_path.generic_u8string();
        std::string text(reinterpret_cast<const char*>(u8.data()), u8.size());
#ifdef _WIN32
        for (char& c : text)
        {
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        }
#endif
        return text;
    };

    // 按根刷新物理身份索引：拦截前一根扫描后、当前根扫描前已登记路径被改为当前根硬链接的场景（P0 ③）
    models_pool_.invalidate_file_id_index();

    // 3D 模型批提交（每批最多 256 个待写文件）：复用封装的 SAVEPOINT + PendingPublish +
    // publish_pending 协议；按 R10 先排序去重取全批来源锁，再借 writer；提交确认后才发布池、计数与 mtime。
    static constexpr std::size_t kModelBatchSize = 256;
    struct PendingModel
    {
        fs::path path;
        std::string utf8;
        SourceStamp stamp;
        FileIdentity identity;
        std::string alias_key;
    };
    struct ReleasedModelCheck
    {
        fs::path path;
        std::string utf8;
        fs::path stored_path;
        std::string stored_utf8;
        SourceStamp stamp;
        FileIdentity identity;
        std::string alias_key;
    };

    auto write_model = [&](const PendingModel& item, storage::Model3DRepository& repo,
                           storage::ImportedFilesRepository& files_repo,
                           const PendingPublish& batch, PendingPublish& local,
                           std::optional<ReleasedModelCheck>& check_out) -> IMP_Result
    {
        // 首次取样与批量取锁之间可能发生同名替换（含同大小同秒级 mtime 替换），先复核物理身份与原精度元数据；
        // 完整规范路径与全批别名/身份复核在 COMMIT 前统一执行，避免逐文件重复 canonical。
        std::error_code pre_ec;
        const auto pre_mtime = fs::last_write_time(item.path, pre_ec);
        const auto pre_size = pre_ec ? std::uintmax_t{0} : fs::file_size(item.path, pre_ec);
        if (pre_ec || pre_mtime != item.stamp.modified || pre_size != item.stamp.size ||
            file_identity(item.path) != item.identity)
            return imp_failed("3D model changed after scanning: " + item.utf8);

        auto found = lookup_model(item.path, item.utf8, item.identity, nullptr, &batch);
        if (!found)
            return imp_failed(found.error().format_message());
        const auto* existing = *found;
        const auto stored = existing ? storage::path_to_utf8(existing->file_path()) : item.utf8;
        // force 只绕过上次执行的快照，同一批已成功 RELEASE 的同一模型（含硬链接别名）无需再写
        if (batch.models.by_path.contains(stored))
            return imp_skipped();
        if ((!item.alias_key.empty() &&
             (!existing || storage::source_key(existing->file_path()) != item.alias_key)) ||
            (stored != item.utf8 && item.alias_key.empty()))
            return imp_failed("3D model alias changed after scanning: " + item.utf8);

        core::Model3D model;
        if (existing)
        {
            if (auto updated = repo.update(*existing); !updated)
                return imp_failed("update 3D model " + stored + ": " +
                                  updated.error().format_message());
            model = *existing;
        }
        else
        {
            model.set_file_path(item.path);
            model.set_format(sexpr::model_format_of(storage::path_to_utf8(item.path.extension())));
            model.set_description(storage::path_to_utf8(item.path.stem()));
            model.set_source("filesystem");
            auto inserted = repo.insert(model);
            if (!inserted)
                return imp_failed("insert 3D model " + stored + ": " +
                                  inserted.error().format_message());
            model = std::move(*inserted);
        }
        const auto mtime_s = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::file_clock::to_sys(item.stamp.modified).time_since_epoch()).count();
        if (auto recorded = files_repo.upsert(stored, mtime_s); !recorded)
            return imp_failed("record 3D model snapshot " + stored + ": " +
                              recorded.error().format_message());
        // 快照写入后、释放保存点前复核物理身份与元数据，拦截 models_3d 与 imported_files DML 期间的替换
        std::error_code check_ec;
        const auto post_mtime = fs::last_write_time(item.path, check_ec);
        const auto post_size = check_ec ? std::uintmax_t{0} : fs::file_size(item.path, check_ec);
        if (check_ec || post_mtime != item.stamp.modified || post_size != item.stamp.size ||
            file_identity(item.path) != item.identity ||
            (stored != item.utf8 && file_identity(model.file_path()) != item.identity))
            return imp_failed("3D model replaced during write: " + item.utf8);
        check_out = ReleasedModelCheck{item.path, item.utf8, model.file_path(), stored,
                                       item.stamp, item.identity, item.alias_key};
        local.mtimes.insert_or_assign(stored, mtime_s);
        local.models.upsert(stored, std::move(model), item.identity);
        return imp_added();
    };

    std::vector<PendingModel> pending_batch;
    pending_batch.reserve(std::min(files.size(), kModelBatchSize));
    bool stop_scanning = false;

    auto flush_batch = [&]()
    {
        if (pending_batch.empty() || cancelled())
        {
            pending_batch.clear();
            return;
        }
        std::vector<std::string> batch_keys;
        batch_keys.reserve(pending_batch.size());
        for (const auto& item : pending_batch)
        {
            batch_keys.push_back(item.stamp.key);
            if (!item.alias_key.empty())
                batch_keys.push_back(item.alias_key);
        }
        auto batch_locks = io::acquire_source_path_locks(batch_keys);
        if (cancelled())
        {
            pending_batch.clear();
            return;
        }

        auto fail_start = [&](const util::Error& error)
        {
            // 延续逐文件导入的口径：只尝试了首个来源，其余待写项尚未开始（IC-027）
            ++report.counts.failed_files;
            report_error(report.counts, "3D model scan: " + error.format_message());
            advance();
            pending_batch.clear();
            stop_scanning = true;
        };
        auto borrowed = db_->borrow_writer();
        if (!borrowed)
            return fail_start(borrowed.error());
        auto& session = *borrowed;
        if (auto begun = session.begin(); !begun)
            return fail_start(begun.error());

        storage::Model3DRepository repo(session);
        storage::ImportedFilesRepository ifr(session);
        PendingPublish batch_publish;
        std::vector<ReleasedModelCheck> released_checks;
        released_checks.reserve(pending_batch.size());
        int batch_imported = 0;
        int batch_skipped = 0;
        int batch_failed = 0;
        int batch_attempted = 0;
        bool abort_batch = false;
        std::string abort_reason;

        for (const auto& item : pending_batch)
        {
            if (cancelled())
                break;

            batch_attempted++;
            if (auto sp = session.savepoint("kforge_model_file"); !sp)
            {
                advance();
                abort_batch = true;
                abort_reason = sp.error().format_message();
                break;
            }

            PendingPublish file_publish;
            std::optional<ReleasedModelCheck> released_check;
            auto written =
                write_model(item, repo, ifr, batch_publish, file_publish, released_check);
            if (!written.is(ImportStatus::Failed))
            {
                if (!session.transaction_active())
                {
                    advance();
                    abort_batch = true;
                    abort_reason = "transaction was automatically rolled back by SQLite";
                    break;
                }
                if (auto released = session.release_savepoint("kforge_model_file"); !released)
                {
                    advance();
                    abort_batch = true;
                    abort_reason = released.error().format_message();
                    break;
                }
                if (written.is(ImportStatus::Skipped))
                {
                    batch_skipped++;
                }
                else
                {
                    merge_publish(batch_publish, std::move(file_publish));
                    if (released_check)
                        released_checks.push_back(std::move(*released_check));
                    batch_imported++;
                }
                advance();
                continue;
            }

            // 单文件失败：先保留首因，再按 D6 核对事务仍活动后局部回滚保存点
            batch_failed++;
            report_error(report.counts, std::move(written.info));
            advance();
            if (!session.transaction_active())
            {
                abort_batch = true;
                abort_reason.clear();  // SQLite 已自动回滚，主因已入账，不重复记控制事件
                break;
            }
            if (auto rolled = session.rollback_to_savepoint("kforge_model_file"); !rolled)
            {
                abort_batch = true;
                abort_reason = rolled.error().format_message();
                break;
            }
            if (!session.transaction_active())
            {
                abort_batch = true;
                abort_reason = "transaction was automatically rolled back by SQLite";
                break;
            }
            if (auto released = session.release_savepoint("kforge_model_file"); !released)
            {
                abort_batch = true;
                abort_reason = released.error().format_message();
                break;
            }
        }

        pending_batch.clear();

        if (abort_batch)
        {
            report.counts.failed_files +=
                static_cast<std::uint64_t>(std::max(0, batch_attempted - batch_skipped));
            if (!abort_reason.empty())
                report_error(report.counts, "3D model batch rolled back: " + abort_reason);
            if (auto rolled = session.rollback(); !rolled)
                report_error(report.counts,
                             "3D model batch ROLLBACK: " + rolled.error().format_message());
            stop_scanning = true;
            return;
        }
        auto rollback_cancelled = [&]()
        {
            report.counts.failed_files += static_cast<std::uint64_t>(batch_failed);
            if (auto rolled = session.rollback(); !rolled)
                report_error(report.counts,
                             "3D model batch ROLLBACK: " + rolled.error().format_message());
            stop_scanning = true;
        };
        if (cancelled())
        {
            rollback_cancelled();
            return;
        }
        if (batch_imported == 0)
        {
            if (auto rolled = session.rollback(); !rolled)
            {
                report_error(report.counts,
                             "3D model batch ROLLBACK: " + rolled.error().format_message());
                stop_scanning = true;
            }
            report.skipped += batch_skipped;
            report.counts.failed_files += static_cast<std::uint64_t>(batch_failed);
            return;
        }
        // 外层 COMMIT 前复验整批全部已 RELEASE 项的物理身份、原精度元数据、流式摘要与别名一致性（P0 ②/③、P1 ①）
        if (cancelled())
        {
            rollback_cancelled();
            return;
        }
        models_pool_.invalidate_file_id_index();
        batch_publish.models.invalidate_file_id_index();
        std::string drift_reason;
        for (const auto& rel : released_checks)
        {
            if (cancelled())
            {
                rollback_cancelled();
                return;
            }
            auto current = source_stamp(rel.path, /*compute_digest=*/true);
            const auto current_fid = file_identity(rel.path);
            if (!current || !same_source_stamp(*current, rel.stamp) ||
                current_fid != rel.identity ||
                (rel.stored_utf8 != rel.utf8 &&
                 (file_identity(rel.stored_path) != rel.identity ||
                  (!rel.alias_key.empty() &&
                   storage::source_key(rel.stored_path) != rel.alias_key))))
            {
                drift_reason = "3D model changed before batch commit: " + rel.utf8;
                break;
            }
            auto recheck = lookup_model(rel.path, rel.utf8, current_fid, nullptr, &batch_publish);
            if (!recheck || *recheck == nullptr ||
                storage::path_to_utf8((*recheck)->file_path()) != rel.stored_utf8)
            {
                drift_reason = recheck
                                   ? ("3D model alias changed before batch commit: " + rel.utf8)
                                   : recheck.error().format_message();
                break;
            }
        }
        if (!drift_reason.empty())
        {
            report.counts.failed_files +=
                static_cast<std::uint64_t>(batch_imported + batch_failed);
            report_error(report.counts, std::move(drift_reason));
            if (auto rolled = session.rollback(); !rolled)
            {
                report_error(report.counts,
                             "3D model batch ROLLBACK: " + rolled.error().format_message());
                stop_scanning = true;
            }
            return;
        }
        if (cancelled())
        {
            rollback_cancelled();
            return;
        }
        if (auto committed = session.commit(); !committed)
        {
            report.counts.failed_files +=
                static_cast<std::uint64_t>(batch_imported + batch_failed);
            report_error(report.counts,
                         "3D model batch commit: " + committed.error().format_message());
            if (auto rolled = session.rollback(); !rolled)
                report_error(report.counts,
                             "3D model batch ROLLBACK: " + rolled.error().format_message());
            stop_scanning = true;
            return;
        }
        publish_pending(std::move(batch_publish));
        report.imported += batch_imported;
        report.skipped += batch_skipped;
        report.counts.failed_files += static_cast<std::uint64_t>(batch_failed);
    };

    for (const auto& path : files)
    {
        if (cancelled() || stop_scanning)
            break;

        // root 已规范化且仅收集常规非链接文件，常规路径无需重复 weakly_canonical
        fs::path store_path = path;
        if (root_ec)
        {
            std::error_code ec;
            auto canon = fs::weakly_canonical(path, ec);
            store_path = ec ? fs::absolute(path, ec) : canon;
            if (ec)
            {
                report.counts.failed_files++;
                report_error(report.counts,
                             "cannot resolve 3D model path: " + storage::path_to_utf8(path));
                advance();
                continue;
            }
        }

        const std::string store_utf8 = storage::path_to_utf8(store_path);
        const std::string model_lock_key = canonical_lock_key(store_path);
        if (model_lock_key.empty())
        {
            report.counts.failed_files++;
            report_error(report.counts, "cannot normalize 3D model path: " + store_utf8);
            advance();
            continue;
        }

        {
            auto lock = io::acquire_source_path_lock(model_lock_key);
            const auto identity = file_identity(store_path);
            if (!identity)
            {
                ++report.counts.failed_files;
                report_error(report.counts, "cannot identify 3D model: " + store_utf8);
                advance();
                continue;
            }
            std::string alias_key;
            if (!models_pool_.by_path.empty())
            {
                auto found = lookup_model(store_path, store_utf8, identity);
                if (!found)
                {
                    ++report.counts.failed_files;
                    report_error(report.counts, found.error().format_message());
                    advance();
                    continue;
                }
                if (const auto* existing = *found)
                {
                    const auto stored = storage::path_to_utf8(existing->file_path());
                    if (imported_model_ids_.contains(existing->id()) ||
                        file_unchanged(store_path, stored))
                    {
                        ++report.skipped;
                        advance();
                        continue;
                    }
                    if (stored != store_utf8)
                        alias_key = storage::source_key(existing->file_path());
                }
            }
            std::error_code stat_ec;
            const auto modified = fs::last_write_time(store_path, stat_ec);
            const auto size = stat_ec ? std::uintmax_t{0} : fs::file_size(store_path, stat_ec);
            if (stat_ec)
            {
                ++report.counts.failed_files;
                report_error(report.counts, "cannot stat 3D model: " + store_utf8);
                advance();
                continue;
            }
            auto digest = io::file_content_digest(store_path, size);
            if (!digest)
            {
                ++report.counts.failed_files;
                report_error(report.counts, "cannot hash 3D model: " + store_utf8 + ": " +
                                                digest.error().format_message());
                advance();
                continue;
            }
            SourceStamp scan_stamp{modified, size, model_lock_key, std::move(*digest)};
            pending_batch.push_back(PendingModel{std::move(store_path), store_utf8,
                                                 std::move(scan_stamp), *identity,
                                                 std::move(alias_key)});
        }
        if (pending_batch.size() >= kModelBatchSize)
            flush_batch();
    }
    if (!cancelled() && !stop_scanning && !pending_batch.empty())
        flush_batch();

    kforge::util::log_info{}("3D SCAN: {} -> {} imported, {} already in DB", dir_str,
                              report.imported, report.skipped);
    return report;
}

bool ImportPipeline::file_unchanged(const fs::path& p)
{
    return file_unchanged(p, storage::path_to_utf8(p));
}

bool ImportPipeline::file_unchanged(const fs::path& disk_path, const std::string& snapshot_key_utf8)
{
    if (force_reimport_)
    {
        // force：本次忽略已缓存 mtime，重新导入启用目标；全局快照表不动
        return false;
    }
    std::error_code ec;
    auto ft = fs::last_write_time(disk_path, ec);
    if (ec)
    {
        return false;  // unreadable mtime → treat as changed (re-import)
    }
    auto mtime_s = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::file_clock::to_sys(ft).time_since_epoch())
                       .count();
    std::lock_guard lock(mtimes_mtx_);
    auto it = file_mtimes_.find(snapshot_key_utf8);
    return it != file_mtimes_.end() && it->second == mtime_s;
}

util::Result<void> ImportPipeline::record_file(const fs::path& p, ImportCounts& counts,
                                               const std::string& expected_digest)
{
    // KF ID 写回后的快照刷新：统一锁序（来源锁 → writer），若给出 expected_digest
    // 则核对磁盘内容仍与刚写回版本一致，禁止把其他编辑的时间记给旧解析结果。
    auto file_lock = io::acquire_source_path_lock(storage::source_key(p));
    auto stamp = source_stamp(p, /*compute_digest=*/!expected_digest.empty());
    if (!stamp)
    {
        report_error(counts, "record snapshot " + p.filename().string() + ": " +
                                 stamp.error().format_message());
        return std::unexpected(stamp.error());
    }
    if (!expected_digest.empty() && stamp->digest != expected_digest)
    {
        auto err = util::Error::make<util::Error::Kind::ValidationError>(
            "source changed before snapshot refresh: " + storage::path_to_utf8(p));
        report_error(counts, "record snapshot " + p.filename().string() + ": " +
                                 err.format_message());
        return std::unexpected(std::move(err));
    }

    auto session = db_->session();
    if (auto begun = session.begin(); !begun)
    {
        report_error(counts, "record snapshot " + p.filename().string() + ": "
                                 + begun.error().format_message());
        return begun;
    }
    PendingPublish publish;
    if (auto recorded = record_file(session, p, publish, &*stamp); !recorded)
    {
        // 主因先报；显式回滚控制失败才追加独立 ROLLBACK 事件
        report_error(counts, "record snapshot " + p.filename().string() + ": "
                                 + recorded.error().format_message());
        if (auto rolled = session.rollback(); !rolled)
        {
            report_error(counts, "record snapshot " + p.filename().string()
                                     + " ROLLBACK: " + rolled.error().format_message());
        }
        return recorded;
    }
    if (auto committed = session.commit(); !committed)
    {
        // 快照没落盘就不发布：COMMIT 主因先报，显式清理失败才追加控制事件
        report_error(counts, "record snapshot " + p.filename().string() + " COMMIT: "
                                 + committed.error().format_message());
        if (auto cleaned = session.rollback(); !cleaned)
        {
            report_error(counts, "record snapshot " + p.filename().string()
                                     + " cleanup ROLLBACK: " + cleaned.error().format_message());
        }
        return committed;
    }
    publish_pending(std::move(publish));
    return {};
}

util::Result<void> ImportPipeline::record_file(storage::DbSession& session, const fs::path& p,
                                               PendingPublish& publish,
                                               const SourceStamp* expected_stamp,
                                               const std::string& snapshot_key_override)
{
    std::filesystem::file_time_type recorded_time{};
    if (expected_stamp != nullptr)
    {
        auto current = source_stamp(p, /*compute_digest=*/!expected_stamp->digest.empty());
        if (!current || !same_source_stamp(*current, *expected_stamp))
        {
            return util::Result<void>(std::unexpected(util::Error::make<util::Error::Kind::IoError>(
                "source changed before snapshot write: " + storage::path_to_utf8(p))));
        }
        recorded_time = expected_stamp->modified;
    }
    else
    {
        std::error_code ec;
        recorded_time = fs::last_write_time(p, ec);
        if (ec)
        {
            return util::Result<void>(std::unexpected(util::Error::make<util::Error::Kind::IoError>(
                "cannot read mtime of " + storage::path_to_utf8(p) + ": " + ec.message())));
        }
    }
    auto mtime_s = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::file_clock::to_sys(recorded_time).time_since_epoch())
                       .count();
    const std::string snapshot_key =
        snapshot_key_override.empty() ? storage::path_to_utf8(p) : snapshot_key_override;
    // 先真正写进 imported_files，成功之后才暂存内存快照（提交成功才发布）
    storage::ImportedFilesRepository ifr(session);
    if (auto stored = ifr.upsert(snapshot_key, mtime_s); !stored)
    {
        return stored;
    }
    publish.mtimes.insert_or_assign(snapshot_key, mtime_s);
    return {};
}

fs::path ImportPipeline::resolve_model_path(std::string_view ref, const fs::path& fp_dir) const
{
    // Shared implementation — see core/io/sexpr/path_util.h (binding manager
    // uses the same resolver when auto-linking models after a re-bind).
    return sexpr::resolve_model_path(ref, fp_dir, model_roots_);
}

}  // namespace kforge::services
