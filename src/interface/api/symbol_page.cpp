#include "interface/api/symbol_page.h"

#include "core/db/database.h"
#include "interface/api/footprint_status_json.h"
#include "interface/api/symbol_summary_json.h"
#include "interface/service/library/symbol_issues.h"
#include "util/logger.h"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <iterator>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#define XXH_INLINE_ALL
#include "third_party/xxhash.h"

namespace kforge::api
{
namespace
{
using json = nlohmann::json;
using Kind = util::Error::Kind;
using Clock = std::chrono::steady_clock;
using Rows = std::vector<storage::SymbolSummaryRow>;
using services::FileCheckContext;
using services::Resolution;

struct IssueRow
{
    size_t index;
    Resolution resolution;
    int severity_rank{2};
};

std::string effective_issue_filter(const std::string& issue_type, bool issue_only)
{
    if (!issue_type.empty())
        return issue_type;
    return issue_only ? "any" : "";
}

std::vector<IssueRow> filter_and_sort_snapshot(const Rows& rows, const services::Snapshot& snapshot,
                                               FileCheckContext& files,
                                               std::string_view issue_filter,
                                               const std::string& sort_by, bool sort_desc)
{
    std::vector<IssueRow> matched;
    matched.reserve(rows.size());
    for (size_t i = 0; i < rows.size(); ++i)
    {
        auto resolution = services::resolve_symbol(rows[i].symbol, snapshot, files);
        if (!issue_filter.empty() &&
            !services::matches_symbol_issue_filter(rows[i].symbol, resolution, issue_filter))
            continue;
        const int rank = (sort_by == "status")
                             ? services::symbol_issue_severity_rank(rows[i].symbol, resolution)
                             : 2;
        matched.push_back({i, std::move(resolution), rank});
    }
    if (sort_by == "status")
    {
        std::stable_sort(matched.begin(), matched.end(),
                         [&](const IssueRow& left, const IssueRow& right) {
                             if (left.severity_rank != right.severity_rank)
                                 return sort_desc ? (left.severity_rank > right.severity_rank)
                                                  : (left.severity_rank < right.severity_rank);
                             const auto& lsym = rows[left.index].symbol;
                             const auto& rsym = rows[right.index].symbol;
                             if (lsym.name() != rsym.name())
                                 return lsym.name() < rsym.name();
                             return lsym.id() < rsym.id();
                         });
    }
    return matched;
}

// The digest identifies an ordered result set, independent of the requested page.
std::string issue_signature(const Rows& rows, const std::vector<IssueRow>& issues)
{
    std::string input;
    input.reserve(issues.size() * 40);
    for (const auto& issue : issues)
    {
        const auto& id = rows[issue.index].symbol.id();
        input += std::to_string(id.size());
        input += ':';
        input += id;
    }
    const auto hash = XXH3_128bits(input.data(), input.size());
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(16) << hash.high64
        << std::setw(16) << hash.low64;
    return out.str();
}

std::optional<int64_t> locate_issue(const Rows& rows, const std::vector<IssueRow>& issues,
                                    const std::string& id)
{
    if (id.empty())
        return std::nullopt;
    auto found = std::ranges::find_if(issues, [&](const IssueRow& row) {
        return rows[row.index].symbol.id() == id;
    });
    if (found == issues.end())
        return std::nullopt;
    return std::distance(issues.begin(), found);
}

util::Result<json> read_facets(const storage::SymbolRepository& repo, storage::SymbolQueryFilter filter)
{
    filter.type_id.clear();
    auto workspace_total = repo.count_summaries(filter);
    if (!workspace_total)
        return std::unexpected(workspace_total.error());
    auto workspace_types = repo.count_summary_types(filter);
    if (!workspace_types)
        return std::unexpected(workspace_types.error());
    auto encode = [](const auto& counts) {
        auto types = json::array();
        for (const auto& [type, count] : counts)
            types.push_back({{"type_id", type}, {"count", count}});
        return types;
    };
    auto scoped = encode(*workspace_types);
    if (filter.component_library_id.empty())
        return json{{"workspace_total", *workspace_total}, {"type_counts", scoped},
                    {"workspace_type_counts", std::move(scoped)}};
    filter.component_library_id.clear();
    auto type_counts = repo.count_summary_types(filter);
    if (!type_counts)
        return std::unexpected(type_counts.error());
    return json{{"workspace_total", *workspace_total}, {"type_counts", encode(*type_counts)},
                {"workspace_type_counts", std::move(scoped)}};
}

json item_json(const storage::SymbolSummaryRow& row, const Resolution& resolution)
{
    auto item = symbol_summary_json(row.symbol, row.locked);
    apply_footprint_status(item, resolution);
    return item;
}

json optional_index(const std::optional<int64_t>& index)
{
    return index ? json(*index) : json(nullptr);
}

util::Error invalid(std::string message)
{
    return util::Error::make<Kind::ValidationError>(std::move(message));
}
}  // namespace

bool is_valid_symbol_sort_by(std::string_view value)
{
    return value.empty() || value == "name" || value == "pins" || value == "type" ||
           value == "footprint" || value == "mpn" || value == "status";
}

util::Result<VerifySymbolSelectionRequest> parse_verify_symbol_selection(const nlohmann::json& body)
{
    if (!body.is_object() || !body.contains("query") || !body["query"].is_object() ||
        !body.contains("ids") || !body["ids"].is_array() || body["ids"].size() > 500)
        return std::unexpected(invalid("Expected a query object and an array of up to 500 IDs"));
    const auto& query = body["query"];
    for (const char* key : {"q", "library", "component_library_id", "type_id",
                            "issue_type", "sort_by", "sort_dir"})
    {
        if (query.contains(key) && !query[key].is_string())
            return std::unexpected(invalid(std::string(key) + " must be a string"));
    }
    if (query.contains("issue_only") && !query["issue_only"].is_boolean())
        return std::unexpected(invalid("issue_only must be a boolean"));
    if (body.contains("anchor_id") && !body["anchor_id"].is_string())
        return std::unexpected(invalid("anchor_id must be a string"));

    const std::string issue_type = query.value("issue_type", std::string());
    if (!services::is_valid_symbol_issue_filter(issue_type))
        return std::unexpected(invalid("Invalid issue_type"));
    const std::string sort_by = query.value("sort_by", std::string("name"));
    if (!is_valid_symbol_sort_by(sort_by))
        return std::unexpected(invalid("Invalid sort_by"));
    const std::string sort_dir = query.value("sort_dir", std::string("asc"));
    if (!sort_dir.empty() && sort_dir != "asc" && sort_dir != "desc")
        return std::unexpected(invalid("Invalid sort_dir"));

    VerifySymbolSelectionRequest request{
        .filter = {.keyword = query.value("q", std::string()),
                   .library_id = query.value("library", std::string()),
                   .component_library_id = query.value("component_library_id", std::string()),
                   .type_id = query.value("type_id", std::string()),
                   .sort_by = sort_by.empty() ? "name" : sort_by,
                   .sort_desc = sort_dir == "desc"},
        .ids = {},
        .anchor_id = body.value("anchor_id", std::string()),
        .issue_only = query.value("issue_only", false),
        .issue_type = issue_type,
    };
    for (const auto& id : body["ids"])
    {
        if (!id.is_string() || id.get_ref<const std::string&>().empty())
            return std::unexpected(invalid("Each ID must be a nonempty string"));
        request.ids.push_back(id.get<std::string>());
    }
    return request;
}

std::shared_ptr<const services::Snapshot> SymbolPageReader::lookup_cached(
    std::uint64_t open_epoch, std::int64_t revision) noexcept
{
    std::lock_guard lock(cache_mutex_);
    if (cached_snapshot_ && cached_epoch_ == open_epoch && cached_revision_ == revision)
    {
        cache_hits_.fetch_add(1, std::memory_order_relaxed);
        return cached_snapshot_;
    }
    return {};
}

std::shared_ptr<const services::Snapshot> SymbolPageReader::build_and_publish(
    std::uint64_t open_epoch, std::int64_t revision, services::Snapshot raw_data)
{
    // 锁外且 reader 释放后建索引
    if (before_index_build_hook_)
        before_index_build_hook_(revision);
    services::build_snapshot_indices(raw_data);
    auto built = std::make_shared<const services::Snapshot>(std::move(raw_data));
    snapshot_builds_.fetch_add(1, std::memory_order_relaxed);

    // 仅当所属打开周期有效且缓存为空或版本更旧时短锁替换；
    // 相同版本先发布者保留，晚到旧构建不覆盖新版本；旧引用在锁外释放。
    std::shared_ptr<const services::Snapshot> dropped;
    {
        std::lock_guard lock(cache_mutex_);
        if (open_epoch == db_.open_epoch())
        {
            const bool same_epoch = cached_snapshot_ && cached_epoch_ == open_epoch;
            if (!cached_snapshot_ || !same_epoch || cached_revision_ < revision)
            {
                dropped = std::exchange(cached_snapshot_, built);
                cached_epoch_ = open_epoch;
                cached_revision_ = revision;
            }
            else if (same_epoch && cached_revision_ == revision)
            {
                redundant_builds_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    dropped.reset();
    return built;
}

util::Result<nlohmann::json> SymbolPageReader::read(const SymbolPageRequest& request)
{
    if (request.limit < 1 || request.limit > 500 || request.offset < 0)
        return std::unexpected(invalid("Invalid page limit or offset"));
    const std::string issue_filter = effective_issue_filter(request.issue_type, request.issue_only);
    if (!services::is_valid_symbol_issue_filter(issue_filter))
        return std::unexpected(invalid("Invalid issue_type"));
    const std::string sort_by = request.filter.sort_by.empty() ? "name" : request.filter.sort_by;
    if (!is_valid_symbol_sort_by(sort_by))
        return std::unexpected(invalid("Invalid sort_by"));

    const bool snapshot_path = !issue_filter.empty() || sort_by == "status";
    storage::SymbolQueryFilter sql_filter = request.filter;
    sql_filter.sort_by = (sort_by == "status") ? "name" : sort_by;
    if (sort_by == "status")
        sql_filter.sort_desc = false;

    int64_t total = 0;
    int64_t offset = request.offset;
    int64_t revision = 0;
    uint64_t open_epoch = 0;
    std::optional<int64_t> located;
    std::vector<core::Uuid> ids;
    Rows rows;
    json facets;
    std::shared_ptr<const services::Snapshot> associated;
    std::optional<services::Snapshot> raw_snapshot;
    Clock::duration session_time{};
    const auto request_start = Clock::now();
    {
        auto read_res = db_.with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                const auto session_start = Clock::now();
                storage::SymbolRepository repo(snap);
                revision = snap.revision();
                open_epoch = snap.open_epoch();
                if (request.include_facets)
                {
                    auto result = read_facets(repo, sql_filter);
                    if (!result)
                        return std::unexpected(result.error());
                    facets = std::move(*result);
                }
                if (!snapshot_path)
                {
                    auto count = repo.count_summaries(sql_filter);
                    if (!count)
                        return std::unexpected(count.error());
                    total = *count;
                    if (!request.locate_id.empty())
                    {
                        auto index = repo.locate_summary(sql_filter, request.locate_id);
                        if (!index)
                            return std::unexpected(index.error());
                        located = *index;
                        if (located)
                            offset = (*located / request.limit) * request.limit;
                    }
                }
                if (snapshot_path || offset < total)
                {
                    if (request.ids_only && !snapshot_path)
                    {
                        auto page = repo.page_ids(sql_filter, offset, request.limit);
                        if (!page)
                            return std::unexpected(page.error());
                        ids = std::move(*page);
                    }
                    else
                    {
                        auto page = repo.page_summaries(sql_filter, snapshot_path ? 0 : offset,
                                                         snapshot_path ? -1 : request.limit);
                        if (!page)
                            return std::unexpected(page.error());
                        rows = std::move(*page);
                        // 空页与无需关联的纯 ID 请求绝不加载快照或建索引
                        if (!rows.empty())
                        {
                            associated = lookup_cached(open_epoch, revision);
                            if (!associated)
                            {
                                auto loaded = services::load_snapshot_light_data(snap);
                                if (!loaded)
                                    return std::unexpected(loaded.error());
                                raw_snapshot.emplace(std::move(*loaded));
                            }
                        }
                    }
                }
                session_time = Clock::now() - session_start;
                return {};
            });
        if (!read_res)
            return std::unexpected(read_res.error());
    }

    if (!associated && raw_snapshot)
        associated = build_and_publish(open_epoch, revision, std::move(*raw_snapshot));

    FileCheckContext files;
    auto items = json::array();
    json result;
    if (snapshot_path)
    {
        const auto matched = associated
            ? filter_and_sort_snapshot(rows, *associated, files, issue_filter, sort_by,
                                       request.filter.sort_desc)
            : std::vector<IssueRow>{};
        total = static_cast<int64_t>(matched.size());
        located = locate_issue(rows, matched, request.locate_id);
        if (located)
            offset = (*located / request.limit) * request.limit;
        if (offset < total)
        {
            const auto end = offset + std::min(request.limit, total - offset);
            for (auto i = offset; i < end; ++i)
            {
                const auto& entry = matched[static_cast<size_t>(i)];
                const auto& row = rows[entry.index];
                if (request.ids_only)
                    ids.push_back(row.symbol.id());
                else
                    items.push_back(item_json(row, entry.resolution));
            }
        }
        result["result_signature"] = issue_signature(rows, matched);
    }
    else if (associated)
    {
        for (const auto& row : rows)
            items.push_back(item_json(row, services::resolve_symbol(row.symbol, *associated, files)));
    }
    if (request.ids_only)
        result["ids"] = std::move(ids);
    else
        result["items"] = std::move(items);
    result["total"] = total;
    result["offset"] = offset;
    result["limit"] = request.limit;
    result["located_index"] = optional_index(located);
    result["instance_id"] = storage::Database::instance_id();
    result["data_revision"] = revision;
    if (request.include_facets)
        result["facets"] = std::move(facets);

    using Microseconds = std::chrono::microseconds;
    util::log_debug{}("symbols page: issue={} sort={} desc={} facets={} session_us={} total_us={} stat_calls={}",
                      issue_filter, sort_by, request.filter.sort_desc, request.include_facets,
                      std::chrono::duration_cast<Microseconds>(session_time).count(),
                      std::chrono::duration_cast<Microseconds>(Clock::now() - request_start).count(),
                      files.stat_calls());
    return result;
}

util::Result<nlohmann::json> SymbolPageReader::verify(const VerifySymbolSelectionRequest& request)
{
    const std::string issue_filter = effective_issue_filter(request.issue_type, request.issue_only);
    if (!services::is_valid_symbol_issue_filter(issue_filter))
        return std::unexpected(invalid("Invalid issue_type"));
    const std::string sort_by = request.filter.sort_by.empty() ? "name" : request.filter.sort_by;
    if (!is_valid_symbol_sort_by(sort_by))
        return std::unexpected(invalid("Invalid sort_by"));

    const bool snapshot_path = !issue_filter.empty() || sort_by == "status";
    storage::SymbolQueryFilter sql_filter = request.filter;
    sql_filter.sort_by = (sort_by == "status") ? "name" : sort_by;
    if (sort_by == "status")
        sql_filter.sort_desc = false;

    Rows rows;
    std::vector<core::Uuid> matched;
    std::vector<core::Uuid> locked;
    std::optional<int64_t> anchor;
    std::shared_ptr<const services::Snapshot> associated;
    std::optional<services::Snapshot> raw_snapshot;
    int64_t revision = 0;
    uint64_t open_epoch = 0;
    {
        auto read_res = db_.with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                storage::SymbolRepository repo(snap);
                revision = snap.revision();
                open_epoch = snap.open_epoch();
                if (snapshot_path)
                {
                    auto candidates = repo.page_summaries(sql_filter, 0, -1);
                    if (!candidates)
                        return std::unexpected(candidates.error());
                    rows = std::move(*candidates);
                    if (!rows.empty())
                    {
                        associated = lookup_cached(open_epoch, revision);
                        if (!associated)
                        {
                            auto loaded = services::load_snapshot_light_data(snap);
                            if (!loaded)
                                return std::unexpected(loaded.error());
                            raw_snapshot.emplace(std::move(*loaded));
                        }
                    }
                }
                else
                {
                    auto verified = repo.match_ids(sql_filter, request.ids);
                    if (!verified)
                        return std::unexpected(verified.error());
                    for (const auto& member : *verified)
                    {
                        matched.push_back(member.id);
                        if (member.locked)
                            locked.push_back(member.id);
                    }
                    if (!request.anchor_id.empty())
                    {
                        auto index = repo.locate_summary(sql_filter, request.anchor_id);
                        if (!index)
                            return std::unexpected(index.error());
                        anchor = *index;
                    }
                }
                return {};
            });
        if (!read_res)
            return std::unexpected(read_res.error());
    }

    if (!associated && raw_snapshot)
        associated = build_and_publish(open_epoch, revision, std::move(*raw_snapshot));

    json result;
    if (snapshot_path)
    {
        FileCheckContext files;
        const auto filtered = associated
            ? filter_and_sort_snapshot(rows, *associated, files, issue_filter, sort_by,
                                       request.filter.sort_desc)
            : std::vector<IssueRow>{};
        const std::unordered_set wanted(request.ids.begin(), request.ids.end());
        for (const auto& entry : filtered)
        {
            const auto& row = rows[entry.index];
            const auto& id = row.symbol.id();
            if (wanted.contains(id))
            {
                matched.push_back(id);
                if (row.locked)
                    locked.push_back(id);
            }
        }
        anchor = locate_issue(rows, filtered, request.anchor_id);
        result["result_signature"] = issue_signature(rows, filtered);
    }
    result["matched_ids"] = std::move(matched);
    result["locked_ids"] = std::move(locked);
    result["anchor_index"] = optional_index(anchor);
    result["instance_id"] = storage::Database::instance_id();
    result["data_revision"] = revision;
    return result;
}

}  // namespace kforge::api
