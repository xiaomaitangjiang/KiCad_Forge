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
};

std::vector<IssueRow> find_issues(const Rows& rows, const services::Snapshot& snapshot,
                                  FileCheckContext& files)
{
    std::vector<IssueRow> issues;
    for (size_t i = 0; i < rows.size(); ++i)
    {
        if (core::is_exempt_from_footprint_check(rows[i].symbol))
            continue;
        auto resolution = services::resolve_symbol(rows[i].symbol, snapshot, files);
        if (!services::classify_symbol_issues(rows[i].symbol, resolution).empty())
            issues.push_back({i, std::move(resolution)});
    }
    return issues;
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

util::Result<VerifySymbolSelectionRequest> parse_verify_symbol_selection(const nlohmann::json& body)
{
    if (!body.is_object() || !body.contains("query") || !body["query"].is_object() ||
        !body.contains("ids") || !body["ids"].is_array() || body["ids"].size() > 500)
        return std::unexpected(invalid("Expected a query object and an array of up to 500 IDs"));
    const auto& query = body["query"];
    for (const char* key : {"q", "library", "component_library_id", "type_id"})
    {
        if (query.contains(key) && !query[key].is_string())
            return std::unexpected(invalid(std::string(key) + " must be a string"));
    }
    if (query.contains("issue_only") && !query["issue_only"].is_boolean())
        return std::unexpected(invalid("issue_only must be a boolean"));
    if (body.contains("anchor_id") && !body["anchor_id"].is_string())
        return std::unexpected(invalid("anchor_id must be a string"));
    VerifySymbolSelectionRequest request{
        .filter = {.keyword = query.value("q", std::string()),
                   .library_id = query.value("library", std::string()),
                   .component_library_id = query.value("component_library_id", std::string()),
                   .type_id = query.value("type_id", std::string())},
        .ids = {},
        .anchor_id = body.value("anchor_id", std::string()),
        .issue_only = query.value("issue_only", false),
    };
    for (const auto& id : body["ids"])
    {
        if (!id.is_string() || id.get_ref<const std::string&>().empty())
            return std::unexpected(invalid("Each ID must be a nonempty string"));
        request.ids.push_back(id.get<std::string>());
    }
    return request;
}

util::Result<std::shared_ptr<const services::Snapshot>> SymbolPageReader::snapshot(
    const storage::DbSession& session, int64_t revision)
{
    if (cached_revision_ != revision)
    {
        auto snapshot = services::load_snapshot_light(session);
        if (!snapshot)
            return std::unexpected(snapshot.error());
        cached_snapshot_ = std::make_shared<services::Snapshot>(std::move(*snapshot));
        cached_revision_ = revision;
    }
    return cached_snapshot_;
}

util::Result<nlohmann::json> SymbolPageReader::read(const SymbolPageRequest& request)
{
    if (request.limit < 1 || request.limit > 500 || request.offset < 0)
        return std::unexpected(invalid("Invalid page limit or offset"));
    int64_t total = 0;
    int64_t offset = request.offset;
    int64_t revision = 0;
    std::optional<int64_t> located;
    std::vector<core::Uuid> ids;
    Rows rows;
    json facets;
    std::shared_ptr<const services::Snapshot> associated;
    Clock::duration session_time{};
    const auto request_start = Clock::now();
    {
        auto session = db_.session();
        const auto session_start = Clock::now();
        storage::SymbolRepository repo(session);
        revision = db_.data_version();
        if (request.include_facets)
        {
            auto result = read_facets(repo, request.filter);
            if (!result)
                return std::unexpected(result.error());
            facets = std::move(*result);
        }
        if (!request.issue_only)
        {
            auto count = repo.count_summaries(request.filter);
            if (!count)
                return std::unexpected(count.error());
            total = *count;
            if (!request.locate_id.empty())
            {
                auto index = repo.locate_summary(request.filter, request.locate_id);
                if (!index)
                    return std::unexpected(index.error());
                located = *index;
                if (located)
                    offset = (*located / request.limit) * request.limit;
            }
        }
        if (request.issue_only || offset < total)
        {
            if (request.ids_only && !request.issue_only)
            {
                auto page = repo.page_ids(request.filter, offset, request.limit);
                if (!page)
                    return std::unexpected(page.error());
                ids = std::move(*page);
            }
            else
            {
                auto page = repo.page_summaries(request.filter, request.issue_only ? 0 : offset,
                                                 request.issue_only ? -1 : request.limit);
                if (!page)
                    return std::unexpected(page.error());
                rows = std::move(*page);
                if (!rows.empty())
                {
                    auto snapshot_result = snapshot(session, revision);
                    if (!snapshot_result)
                        return std::unexpected(snapshot_result.error());
                    associated = std::move(*snapshot_result);
                }
            }
        }
        session_time = Clock::now() - session_start;
    }

    FileCheckContext files;
    auto items = json::array();
    json result;
    if (request.issue_only)
    {
        const auto issues = associated ? find_issues(rows, *associated, files) : std::vector<IssueRow>{};
        total = static_cast<int64_t>(issues.size());
        located = locate_issue(rows, issues, request.locate_id);
        if (located)
            offset = (*located / request.limit) * request.limit;
        if (offset < total)
        {
            const auto end = offset + std::min(request.limit, total - offset);
            for (auto i = offset; i < end; ++i)
            {
                const auto& issue = issues[static_cast<size_t>(i)];
                const auto& row = rows[issue.index];
                if (request.ids_only)
                    ids.push_back(row.symbol.id());
                else
                    items.push_back(item_json(row, issue.resolution));
            }
        }
        result["result_signature"] = issue_signature(rows, issues);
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
    util::log_debug{}("symbols page: issue={} facets={} session_us={} total_us={} stat_calls={}",
                      request.issue_only, request.include_facets,
                      std::chrono::duration_cast<Microseconds>(session_time).count(),
                      std::chrono::duration_cast<Microseconds>(Clock::now() - request_start).count(),
                      files.stat_calls());
    return result;
}

util::Result<nlohmann::json> SymbolPageReader::verify(const VerifySymbolSelectionRequest& request)
{
    Rows rows;
    std::vector<core::Uuid> matched;
    std::vector<core::Uuid> locked;
    std::optional<int64_t> anchor;
    std::shared_ptr<const services::Snapshot> associated;
    int64_t revision;
    {
        auto session = db_.session();
        storage::SymbolRepository repo(session);
        revision = db_.data_version();
        if (request.issue_only)
        {
            auto candidates = repo.page_summaries(request.filter, 0, -1);
            if (!candidates)
                return std::unexpected(candidates.error());
            rows = std::move(*candidates);
            if (!rows.empty())
            {
                auto snapshot_result = snapshot(session, revision);
                if (!snapshot_result)
                    return std::unexpected(snapshot_result.error());
                associated = std::move(*snapshot_result);
            }
        }
        else
        {
            auto verified = repo.match_ids(request.filter, request.ids);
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
                auto index = repo.locate_summary(request.filter, request.anchor_id);
                if (!index)
                    return std::unexpected(index.error());
                anchor = *index;
            }
        }
    }
    json result;
    if (request.issue_only)
    {
        FileCheckContext files;
        const auto issues = associated ? find_issues(rows, *associated, files) : std::vector<IssueRow>{};
        const std::unordered_set wanted(request.ids.begin(), request.ids.end());
        for (const auto& issue : issues)
        {
            const auto& row = rows[issue.index];
            const auto& id = row.symbol.id();
            if (wanted.contains(id))
            {
                matched.push_back(id);
                if (row.locked)
                    locked.push_back(id);
            }
        }
        anchor = locate_issue(rows, issues, request.anchor_id);
        result["result_signature"] = issue_signature(rows, issues);
    }
    result["matched_ids"] = std::move(matched);
    result["locked_ids"] = std::move(locked);
    result["anchor_index"] = optional_index(anchor);
    result["instance_id"] = storage::Database::instance_id();
    result["data_revision"] = revision;
    return result;
}

}  // namespace kforge::api
