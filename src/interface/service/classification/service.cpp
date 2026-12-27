#include "interface/service/classification/service.h"

#include "core/db/database.h"
#include "core/model/type_registry.h"
#include "core/repo/repositories.h"
#include "util/logger.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kforge::services {

const char* ClassificationService::write_status_name(WriteStatus status)
{
    switch (status)
    {
        case WriteStatus::ReadOnly: return "read_only";
        case WriteStatus::NotEligible: return "not_eligible";
        case WriteStatus::Unchanged: return "unchanged";
        case WriteStatus::NotAttempted: return "not_attempted";
        case WriteStatus::Updated: return "updated";
        case WriteStatus::SourceChanged: return "source_changed";
        case WriteStatus::CasSkipped: return "cas_skipped";
        case WriteStatus::OutOfScope: return "out_of_scope";
        case WriteStatus::Deleted: return "deleted";
        case WriteStatus::RolledBack: return "rolled_back";
    }
    return "read_only";
}

namespace
{

using classifier::Decision;
using classifier::MatchSample;
using classifier::MatchStatus;
using WriteStatus = ClassificationService::WriteStatus;
using Kind = util::Error::Kind;

/// 每批一个短事务的边界：与旧实现一致，500 条后提交并释放 DB 锁。
constexpr std::size_t kBatchSize = 500;
/// 明细默认上限（计数不受它影响，扫描永不提前停止）。
constexpr std::size_t kDefaultDetailLimit = 100;

struct SessionTiming
{
    using Clock = std::chrono::steady_clock;
    std::chrono::microseconds total{};
    std::chrono::microseconds longest{};

    void record(Clock::time_point acquired)
    {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - acquired);
        total += elapsed;
        longest = std::max(longest, elapsed);
    }
};

/// 对外展示用的类型 ID：已决候选优先，其次保留已有原值（含 custom/未注册 ID），
/// 两者都没有才算 Unknown。
std::string effective_type_id(const std::string& decided, const std::string& current)
{
    if (!decided.empty()) return decided;
    if (!current.empty()) return current;
    return core::builtin_component_id(core::ComponentType::Unknown);
}

/// 已有类型身份（内置 / custom / 未注册历史 ID）一律保护：只有 NULL/空串与
/// 字面 "Unknown" 属于「还没有类型」，才允许被配置候选补齐。
bool is_known_type(const std::string& raw_type_id)
{
    return !raw_type_id.empty()
           && raw_type_id != core::builtin_component_id(core::ComponentType::Unknown);
}

/// 结果里的类型身份：已知身份原样；否则用配置候选；两者都没有显示 Unknown。
std::string displayed_type_id(const std::string& raw_type_id,
                              const std::string& decided_type_id)
{
    if (is_known_type(raw_type_id)) return raw_type_id;
    return effective_type_id(decided_type_id, raw_type_id);
}

/// 命中依据摘要（字段:条目 id -> 类型 + 规则优先级）；不带可能超长的字段原文。
std::string evidence_text(const classifier::MatchEvidence& evidence)
{
    std::string text = std::string(classifier::match_field_name(evidence.field)) + ":"
                       + evidence.id + " -> " + evidence.type_id;
    if (evidence.source == classifier::MatchEvidenceSource::Rule)
        text += " (priority " + std::to_string(evidence.priority) + ")";
    else
        text += " (exception)";
    return text;
}

/// 一行的判定事实：raw/sample 取自同一次仓储读快照。已知身份先保护、不跑 regex，
/// 也没有候选/依据；其余行才走真实核心决策。整份计划与单符号只读共用这一处。
struct RowFacts
{
    std::string raw_type_id;
    MatchSample sample;
    bool is_protected = false;
    Decision decision;                 // protected 时保持默认值，不采用
    std::string candidate_type_id;     // 只有 eligible 且 Matched 时非空
    bool would_update = false;
    bool unchanged = false;
};

RowFacts evaluate_row(const classifier::MatchingSnapshot& snapshot, const core::Symbol& symbol,
                      classifier::RegexSession& regex)
{
    RowFacts facts;
    facts.raw_type_id = symbol.component_type_id;
    facts.sample = MatchSample::from_symbol(symbol);
    if (is_known_type(facts.raw_type_id))
    {
        facts.is_protected = true;
        return facts;   // 已知身份：跳过 regex，不伪造候选与依据
    }
    facts.decision = snapshot.evaluate(facts.sample, regex);
    if (facts.decision.matched())
    {
        facts.candidate_type_id = facts.decision.type_id;
        // 候选与原值相同（例如 Matched 到字面 Unknown 而原值已是 Unknown）不排入写计划
        facts.would_update = !facts.candidate_type_id.empty()
                             && facts.candidate_type_id != facts.raw_type_id;
        facts.unchanged = !facts.would_update;
    }
    return facts;
}

/// 决策/保护状态名：known 行是独立的业务状态 "protected"，其余沿用核心状态名。
const char* row_status_name(const RowFacts& facts)
{
    if (facts.is_protected) return "protected";
    return classifier::match_status_name(facts.decision.status);
}

/// 只读路径的写状态原因（preview / classify_symbol 从不尝试写）。
const char* readonly_reason(const RowFacts& facts)
{
    if (facts.is_protected) return "read only: existing type identity is kept";
    if (facts.would_update) return "read only: candidate differs from the stored type";
    if (facts.decision.matched()) return "read only: stored type already equals the candidate";
    return "read only: no write candidate";
}

/// apply 计划的初始写状态：protected/nonmatched 没有可写候选；Matched 里候选等于原值
/// 的不需要写；真正待写的候选在本批开始前是 NotAttempted。
WriteStatus planned_write_status(const RowFacts& facts)
{
    if (facts.is_protected || !facts.decision.matched()) return WriteStatus::NotEligible;
    return facts.would_update ? WriteStatus::NotAttempted : WriteStatus::Unchanged;
}

std::string planned_write_reason(const RowFacts& facts)
{
    if (facts.is_protected) return "not eligible: protected by an existing type identity";
    if (!facts.decision.matched())
        return std::string("not eligible: ")
               + classifier::match_status_name(facts.decision.status);
    if (facts.would_update) return "not attempted: pending the write batch";
    return "unchanged: stored type already equals the candidate";
}

/// 同一次读快照的事实 → 对外 DTO（旧字段与新字段一次填齐，避免第二套易漂移判定）。
void fill_result(const RowFacts& facts, const core::Symbol& symbol, const std::string& symbol_id,
                 const std::string& component_library_id, ClassificationService::Result& result)
{
    result.symbol_name = symbol.name();
    result.symbol_id = symbol_id;
    result.library_id = symbol.library_id();
    result.component_library_id = component_library_id;
    result.status = row_status_name(facts);
    result.reason = facts.is_protected ? "protected: existing component type is kept"
                                       : facts.decision.reason;
    result.evidence.clear();
    result.evidence.reserve(facts.decision.evidence.size());
    for (const auto& evidence : facts.decision.evidence)
        result.evidence.push_back(evidence_text(evidence));
    result.raw_type_id = facts.raw_type_id;
    result.sample = facts.sample;
    result.candidate_type_id = facts.candidate_type_id;
    result.structured_evidence = facts.decision.evidence;
    result.is_protected = facts.is_protected;
    result.would_update = facts.would_update;
    result.type_id = displayed_type_id(facts.raw_type_id, facts.candidate_type_id);
    result.type_name = core::TypeRegistry::instance().component_display(result.type_id);
    // 只读是默认：写回路径会按计划/提交结果覆盖成真实写过程状态
    result.write_status = WriteStatus::ReadOnly;
    result.write_reason = readonly_reason(facts);
}

/// 一次待写回的类型变更。CAS 需要分类时读到的原值（NULL/空串读成空串），
/// 期间被人改过就放弃这一条，绝不拿旧快照覆盖。
struct PendingTypeUpdate
{
    std::string symbol_id;
    std::string expected_type_id;
    std::string new_type_id;
    /// 决策时六个真实来源字段的原值（缺失与空串是两回事）
    MatchSample expected;
    /// 进入 capped 明细的行才有：写过程状态要回写到同一条明细上
    std::optional<std::size_t> detail_index;
};

struct ClassificationPlan
{
    ClassificationService::Summary summary;
    std::vector<PendingTypeUpdate> updates;
};

/// 六个匹配来源字段逐项相等才算「来源没变」：不改大小写、不 trim，
/// optional 的缺失与显式空串也区分开。不比较整 properties_json / data_version。
bool same_match_inputs(const MatchSample& expected, const MatchSample& current)
{
    return expected.name == current.name && expected.value == current.value
           && expected.model == current.model && expected.reference == current.reference
           && expected.description == current.description
           && expected.keywords == current.keywords;
}

// A stale attempt returns an empty optional. Repository failures propagate directly.
util::Result<std::optional<ClassificationPlan>> scan_plan(
    storage::Database& db, const classifier::MatchingSnapshot& snapshot,
    std::size_t detail_limit, bool writable, const storage::SymbolScope& scope)
{
    ClassificationPlan plan;
    auto& counts = plan.summary;
    counts.revision = snapshot.revision();
    const auto started = SessionTiming::Clock::now();
    SessionTiming locks;
    std::vector<storage::ClassificationRow> detail_rows;
    {
        auto init_res = db.with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                const auto acquired = SessionTiming::Clock::now();
                counts.data_revision = snap.revision();
                if (auto valid = scope.validate(snap); !valid)
                    return std::unexpected(valid.error());
                storage::SymbolRepository repo(snap);
                auto totals = repo.classification_counts(scope);
                if (!totals) return std::unexpected(totals.error());
                counts.total = totals->total;
                counts.protected_count = totals->protected_count;
                auto rows = repo.classification_rows(scope, false, detail_limit);
                if (!rows) return std::unexpected(rows.error());
                detail_rows = std::move(*rows);
                locks.record(acquired);
                return {};
            });
        if (!init_res) return std::unexpected(init_res.error());
    }

    std::unordered_map<std::string, std::size_t> detail_indices;
    counts.results.resize(detail_rows.size());
    auto fill_detail = [&](std::size_t index, const RowFacts& facts, const core::Symbol& symbol,
                           const std::string& component_library_id) {
        auto& result = counts.results[index];
        fill_result(facts, symbol, symbol.id(), component_library_id, result);
        if (writable)
        {
            result.write_status = planned_write_status(facts);
            result.write_reason = planned_write_reason(facts);
        }
    };
    classifier::RegexSession regex;
    for (std::size_t i = 0; i < detail_rows.size(); ++i)
    {
        const auto& symbol = detail_rows[i].symbol;
        if (is_known_type(symbol.component_type_id))
            fill_detail(i, evaluate_row(snapshot, symbol, regex), symbol,
                        detail_rows[i].component_library_id);
        else
            detail_indices.emplace(symbol.id(), i);
    }

    constexpr std::size_t kReadPageSize = 500;
    std::optional<std::pair<std::string, std::string>> cursor;
    for (;;)
    {
        std::vector<storage::ClassificationRow> rows;
        bool stale_batch = false;
        auto page_res = db.with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                const auto acquired = SessionTiming::Clock::now();
                if (snap.revision() != counts.data_revision)
                {
                    stale_batch = true;
                    locks.record(acquired);
                    return {};
                }
                auto page = storage::SymbolRepository(snap).classification_rows(
                    scope, true, kReadPageSize, cursor);
                if (!page) return std::unexpected(page.error());
                rows = std::move(*page);
                locks.record(acquired);
                return {};
            });
        if (!page_res) return std::unexpected(page_res.error());
        if (stale_batch) return std::nullopt;
        for (const auto& row : rows)
        {
            const auto& symbol = row.symbol;
            auto facts = evaluate_row(snapshot, symbol, regex);
            switch (facts.decision.status)
            {
                case MatchStatus::Matched: ++counts.matched; break;
                case MatchStatus::Unmatched: ++counts.unmatched; break;
                case MatchStatus::Conflict: ++counts.conflicts; break;
                case MatchStatus::InputTooLong: ++counts.input_too_long; break;
                case MatchStatus::EvaluationLimit: ++counts.evaluation_limited; break;
                case MatchStatus::EvaluationError: ++counts.evaluation_errors; break;
            }
            if (facts.would_update) ++counts.would_update;
            else if (facts.unchanged) ++counts.unchanged;

            std::optional<std::size_t> detail_index;
            if (auto it = detail_indices.find(symbol.id()); it != detail_indices.end())
            {
                detail_index = it->second;
                fill_detail(*detail_index, facts, symbol, row.component_library_id);
            }
            if (writable && facts.would_update)
                plan.updates.push_back({symbol.id(), std::move(facts.raw_type_id),
                    std::move(facts.candidate_type_id), std::move(facts.sample), detail_index});
        }
        if (rows.size() < kReadPageSize) break;
        const auto& last = rows.back().symbol;
        cursor.emplace(last.name(), last.id());
    }
    {
        bool stale_end = false;
        auto end_res = db.with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                const auto acquired = SessionTiming::Clock::now();
                if (snap.revision() != counts.data_revision)
                    stale_end = true;
                locks.record(acquired);
                return {};
            });
        if (!end_res) return std::unexpected(end_res.error());
        if (stale_end) return std::nullopt;
    }
    util::log_debug{}("Classification scan total={} elapsed_ms={} read_lock_total_us={} read_lock_max_us={}",
        counts.total, std::chrono::duration_cast<std::chrono::milliseconds>(
            SessionTiming::Clock::now() - started).count(), locks.total.count(), locks.longest.count());
    return std::move(plan);
}

util::Result<ClassificationPlan> build_plan(
    storage::Database& db, const classifier::MatchingSnapshot& snapshot,
    std::size_t detail_limit, bool writable, const storage::SymbolScope& scope)
{
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        auto result = scan_plan(db, snapshot, detail_limit, writable, scope);
        if (!result) return std::unexpected(result.error());
        if (*result) return std::move(**result);
    }
    return std::unexpected(util::Error::make<Kind::ServiceError>(
        "Database changed during classification scan; retry the operation"));
}

/// 把上一批失败包装成旧格式的兼容错误：此前已提交多少条必须写清楚。
util::Error batch_failed(std::uint64_t committed, const util::Error& error)
{
    return util::Error(error.kind(),
                       "classification stopped after " + std::to_string(committed)
                           + " committed type updates: " + error.format_message());
}

/// 一批里一条候选的局部写结果：只在 COMMIT 成功后发布到明细上。
struct BatchEntry
{
    std::optional<std::size_t> detail_index;
    WriteStatus status = WriteStatus::NotAttempted;
    std::string reason;
};

void mark_detail(ClassificationService::Summary& summary, const std::optional<std::size_t>& index,
                 WriteStatus status, std::string reason)
{
    if (!index || *index >= summary.results.size())
        return;   // 明细被上限截掉的行只计数量，不额外补读报告
    ClassificationService::Result& result = summary.results[*index];
    result.write_status = status;
    result.write_reason = std::move(reason);
}

void mark_range(ClassificationService::Summary& summary,
                const std::vector<PendingTypeUpdate>& updates, std::size_t begin, std::size_t end,
                WriteStatus status, const char* reason)
{
    for (std::size_t index = begin; index < end; ++index)
        mark_detail(summary, updates[index].detail_index, status, reason);
}

/// 按 500 条短事务写回。每批在自己的作用域里取 DbSession：COMMIT 与局部状态发布
/// 结束后析构释放 DB 锁，再进入下一批；批内任何一步失败都整批回滚并报错，
/// updated / source_changed / cas_skipped / deleted 只在 commit 成功后发布。
/// 返回 nullopt = 全部提交。
std::optional<util::Error> apply_updates(storage::Database& db,
                                         ClassificationService::Summary& summary,
                                         const std::vector<PendingTypeUpdate>& updates,
                                         const storage::SymbolScope& scope)
{
    SessionTiming locks;
    for (std::size_t offset = 0; offset < updates.size(); offset += kBatchSize)
    {
        const std::size_t end = std::min(offset + kBatchSize, updates.size());
        std::optional<util::Error> failure;
        std::vector<BatchEntry> entries;
        entries.reserve(end - offset);
        int updated = 0;
        int source_changed = 0;
        int cas_skipped = 0;
        int deleted = 0;
        int out_of_scope = 0;
        {
            storage::DbSession session = db.session();
            const auto acquired = SessionTiming::Clock::now();
            auto begun = session.begin();
            if (!begun)
            {
                // 没有事务：本批与后续候选都没被尝试过，绝不算 RolledBack
                mark_range(summary, updates, offset, end, WriteStatus::NotAttempted,
                           "not attempted: batch transaction could not begin");
                mark_range(summary, updates, end, updates.size(), WriteStatus::NotAttempted,
                           "not attempted: an earlier batch failed");
                summary.not_attempted += static_cast<int>(updates.size() - offset);
                return batch_failed(summary.type_updated, begun.error());
            }

            storage::SymbolRepository repo(session);
            for (std::size_t index = offset; index < end; ++index)
            {
                const PendingTypeUpdate& item = updates[index];
                // 批内重读当前行：只比较六个真实来源字段 + 原类型，不比较其他列
                auto current = repo.classification_row(item.symbol_id);
                if (!current)
                {
                    if (current.error().kind() == Kind::NotFound)
                    {
                        deleted++;   // 行已删除：跳过，不是错误
                        entries.push_back({item.detail_index, WriteStatus::Deleted,
                                           "deleted: row no longer exists"});
                        continue;
                    }
                    failure = current.error();
                    break;
                }
                if (!scope.contains(current->component_library_id, current->symbol.library_id()))
                {
                    ++out_of_scope;
                    entries.push_back({item.detail_index, WriteStatus::OutOfScope,
                                       "out of scope: symbol no longer belongs to the requested library"});
                    continue;
                }
                if (!same_match_inputs(item.expected, MatchSample::from_symbol(current->symbol)))
                {
                    source_changed++;   // 决策所依据的输入已经被改：旧结论作废
                    entries.push_back({item.detail_index, WriteStatus::SourceChanged,
                                       "source changed: matching inputs differ at write time"});
                    continue;
                }
                // 原值仍等于决策时读到的原始 ID（NULL/空串都按空串比较）才写这一列
                auto changed = repo.update_component_type_if_current(item.symbol_id,
                                                                     item.expected_type_id,
                                                                     item.new_type_id);
                if (!changed)
                {
                    failure = changed.error();
                    break;
                }
                if (*changed)
                {
                    updated++;
                    entries.push_back({item.detail_index, WriteStatus::Updated,
                                       "updated: type written in a committed batch"});
                }
                else
                {
                    cas_skipped++;   // 并发改了类型 / 值本来就相同
                    entries.push_back({item.detail_index, WriteStatus::CasSkipped,
                                       "cas skipped: stored type changed since the decision"});
                }
            }

            if (!failure)
            {
                auto committed = session.commit();
                if (!committed)
                    failure = committed.error();
                else if (updated > 0)
                {
                    // 分类写回按实际提交版本（非内存镜像）
                    if (auto rev = session.last_committed_revision())
                        summary.data_revision = *rev;
                    else
                        summary.data_revision = db.data_version();
                }
            }
            locks.record(acquired);
        }   // 未提交事务在这里真实回滚，DB 锁随即释放

        if (failure)
        {
            // 当前批全部候选未提交；后续候选从未开始
            mark_range(summary, updates, offset, end, WriteStatus::RolledBack,
                       "rolled back: the current batch was not committed");
            mark_range(summary, updates, end, updates.size(), WriteStatus::NotAttempted,
                       "not attempted: an earlier batch failed");
            summary.rolled_back += static_cast<int>(end - offset);
            summary.not_attempted += static_cast<int>(updates.size() - end);
            return batch_failed(summary.type_updated, *failure);
        }

        // 只有真正提交成功才发布这一批的计数与明细状态
        for (const auto& entry : entries)
            mark_detail(summary, entry.detail_index, entry.status, entry.reason);
        summary.type_updated += updated;
        summary.source_changed += source_changed;
        summary.cas_skipped += cas_skipped;
        summary.deleted += deleted;
        summary.out_of_scope += out_of_scope;
    }
    if (!updates.empty())
        util::log_debug{}("Classification write candidates={} write_lock_total_us={} write_lock_max_us={}",
            updates.size(), locks.total.count(), locks.longest.count());
    return std::nullopt;
}

}  // namespace

ClassificationService::ClassificationService(storage::Database* db,
                                             classifier::TypeMatchingStore* matching_store)
    : db_(db), matching_store_(matching_store ? matching_store
                                            : &classifier::TypeMatchingStore::instance()) {}

util::Result<ClassificationService::Summary>
ClassificationService::preview_all(std::shared_ptr<const classifier::MatchingSnapshot> draft,
                                   std::size_t detail_limit, const storage::SymbolScope& scope)
{
    // 健康判定与操作 lease 与 draft 无关：坏配置 / 未 load 的 store 在读 DB 之前拒绝。
    // 这份 lease 一直持到整次读与计算结束，draft 只替换求值快照。
    auto acquired = matching_store_->acquire_business_snapshot();
    if (!acquired)
        return std::unexpected(acquired.error());
    std::shared_ptr<const classifier::MatchingSnapshot> lease = std::move(*acquired);

    const classifier::MatchingSnapshot& evaluation = draft ? *draft : *lease;
    auto plan = build_plan(*db_, evaluation, detail_limit, /*writable=*/false, scope);
    if (!plan)
        return std::unexpected(plan.error());
    // 预览不写库：type_updated 恒为 0，would_update 等计划事实照实上报
    plan->summary.type_updated = 0;
    return std::move(plan->summary);
}

util::Result<ClassificationService::ApplyReport>
ClassificationService::apply_all(std::optional<std::uint64_t> expected_revision,
                                 const storage::SymbolScope& scope)
{
    // 健康判定 + lease 登记在取得 DbSession 之前原子完成；这份 lease 一直持有到
    // 所有 commit/rollback 结束，绝不在这里换用「最后有效快照」。
    auto acquired = matching_store_->acquire_business_snapshot();
    if (!acquired)
        return std::unexpected(acquired.error());
    std::shared_ptr<const classifier::MatchingSnapshot> lease = std::move(*acquired);

    if (expected_revision && lease->revision() != *expected_revision)
        return std::unexpected(util::Error::make<Kind::ServiceError>(
            "stale matching revision: expected " + std::to_string(*expected_revision)
            + ", current " + std::to_string(lease->revision())));

    auto plan = build_plan(*db_, *lease, kDefaultDetailLimit, /*writable=*/true, scope);
    if (!plan)
        return std::unexpected(plan.error());

    ApplyReport report;
    report.summary = std::move(plan->summary);
    report.error = apply_updates(*db_, report.summary, plan->updates, scope);
    if (report.summary.type_updated == 0)
    {
        // 零更新时重新复核持久化主库版本
        auto rev = db_->with_read_snapshot(
            [](const storage::ReadSnapshot& snap) -> util::Result<std::int64_t> {
                return snap.revision();
            });
        if (!rev)
            return std::unexpected(rev.error());
        report.summary.data_revision = *rev;
    }
    return report;
}

util::Result<ClassificationService::Summary> ClassificationService::classify_all()
{
    auto report = apply_all({});
    if (!report)
        return std::unexpected(report.error());
    if (report->error)
        return std::unexpected(*report->error);
    return std::move(report->summary);
}

util::Result<std::vector<ClassificationService::Result>>
ClassificationService::classify_symbol(const std::string& symbol_id)
{
    // 同一健康门：坏配置 / 未 load 的 store 一律拒绝，只读接口也不能例外
    auto acquired = matching_store_->acquire_business_snapshot();
    if (!acquired)
        return std::unexpected(acquired.error());
    std::shared_ptr<const classifier::MatchingSnapshot> lease = std::move(*acquired);

    storage::ClassificationRow row_data;
    {
        auto read_res = db_->with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                auto row = storage::SymbolRepository(snap).classification_row(symbol_id);
                if (!row) return std::unexpected(row.error());
                row_data = std::move(*row);
                return {};
            });
        if (!read_res) return std::unexpected(read_res.error());
    }

    // 与批量同一条判定内核：known 先保护、不跑 regex；会话已释放才求值
    classifier::RegexSession regex;
    const RowFacts facts = evaluate_row(*lease, row_data.symbol, regex);

    Result result;
    fill_result(facts, row_data.symbol, symbol_id, row_data.component_library_id, result);
    return std::vector<Result>{std::move(result)};
}

}  // namespace kforge::services
