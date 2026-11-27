#include "interface/api/duplicate_scan.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <httplib.h>

#include "interface/api/type_matching.h"
#include "interface/service/classification/duplicates.h"

namespace kforge::api
{
namespace
{
using nlohmann::json;
using services::DuplicateScan;

constexpr std::size_t kGroupsPerPage = 15;
constexpr std::size_t kMembersPerGroup = 25;

class ScanStore
{
public:
    std::size_t save(DuplicateScan scan)
    {
        auto snapshot = std::make_shared<const DuplicateScan>(std::move(scan));
        std::lock_guard lock(mutex_);
        const auto id = ++next_id_;
        scans_.emplace_back(id, std::move(snapshot));
        if (scans_.size() > 4) scans_.pop_front();
        return id;
    }

    std::shared_ptr<const DuplicateScan> get(std::size_t id)
    {
        std::lock_guard lock(mutex_);
        for (const auto& [key, scan] : scans_)
            if (key == id) return scan;
        return {};
    }

    std::mutex scan_mutex;

private:
    std::mutex mutex_;
    std::size_t next_id_{};
    std::deque<std::pair<std::size_t, std::shared_ptr<const DuplicateScan>>> scans_;
};

void respond(httplib::Response& response, const json& payload, int status = 200)
{
    response.status = status;
    response.set_content(payload.dump(-1, ' ', false, json::error_handler_t::replace),
                         "application/json");
}

std::optional<std::size_t> number(const httplib::Request& req, const char* key,
                                  std::optional<std::size_t> fallback = {})
{
    if (!req.has_param(key)) return fallback;
    const auto value = req.get_param_value(key);
    std::size_t number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (error != std::errc{} || end != value.data() + value.size()) return std::nullopt;
    return number;
}

json group_page(const DuplicateScan& scan, std::size_t index, std::size_t offset = 0)
{
    const auto& group = scan.groups[index];
    json members = json::array();
    for (std::size_t i = offset; i < group.members.size() && i - offset < kMembersPerGroup; ++i)
    {
        const auto& row = scan.rows[group.members[i]];
        members.push_back({{"id", row.id}, {"name", row.name}, {"library_id", row.library_id},
            {"library_name", row.library_name}, {"component_library_id", row.component_library_id},
            {"component_library_name", row.component_library_name}, {"lcsc_id", row.lcsc_id},
            {"manufacturer", row.manufacturer}, {"mpn", row.mpn}, {"footprint", row.footprint},
            {"pin_count", row.pin_count}});
        if (group.differences.contains("pins"))
        {
            const auto pins = json::parse(row.pins, nullptr, false);
            if (!pins.is_array()) continue;
            constexpr std::size_t pin_limit = 32;
            auto& member = members.back();
            member["pins"] = json::array();
            for (std::size_t pin = 0; pin < std::min(pins.size(), pin_limit); ++pin)
                if (pins[pin].is_object()) member["pins"].push_back(pins[pin]);
            member["remaining_pins"] = pins.size() - member["pins"].size();
        }
    }
    return {{"index", index}, {"evidence", group.evidence}, {"key", group.key},
            {"differences", group.differences}, {"members", std::move(members)},
            {"member_count", group.members.size()}, {"member_offset", offset},
            {"member_page_size", kMembersPerGroup}};
}

json scan_page(const DuplicateScan& scan, std::size_t id, std::size_t offset)
{
    json groups = json::array();
    for (std::size_t i = offset; i < scan.groups.size() && i - offset < kGroupsPerPage; ++i)
        groups.push_back(group_page(scan, i));
    return {{"ok", true}, {"scan_id", id}, {"instance_id", storage::Database::instance_id()},
            {"data_revision", scan.data_revision}, {"symbols", scan.rows.size()},
            {"unchecked_count", scan.unchecked_count}, {"group_count", scan.groups.size()},
            {"offset", offset}, {"page_size", kGroupsPerPage}, {"groups", std::move(groups)}};
}
}  // namespace

void register_duplicate_scan_routes(httplib::Server& server, storage::Database& db)
{
    auto cache = std::make_shared<ScanStore>();
    server.Post("/api/duplicate-symbols/scan",
        [cache, &db](const httplib::Request& request, httplib::Response& response) {
            auto body = type_matching_parse_request_body(request.body.empty() ? "{}" : request.body);
            if (!body) return respond(response, type_matching_error(body.error().format_message()), 400);
            const auto keys = type_matching_detail::validate_keys(*body, {"component_library_id", "library_id"});
            if (!keys.empty()) return respond(response, type_matching_error(keys), 400);
            auto scope = type_matching_detail::scope(*body);
            if (!scope) return respond(response, type_matching_error(scope.error().format_message()), 400);
            std::unique_lock lock(cache->scan_mutex, std::try_to_lock);
            if (!lock)
                return respond(response, type_matching_error("A duplicate scan is already running"), 503);
            auto scan = services::scan_duplicate_symbols(db, *scope, request.is_connection_closed);
            if (!scan)
                return respond(response, type_matching_error(scan.error().format_message()),
                    scan.error().kind() == util::Error::Kind::ValidationError ? 400 : 409);
            const auto id = cache->save(std::move(*scan));
            respond(response, scan_page(*cache->get(id), id, 0));
        });
    server.Get("/api/duplicate-symbols",
        [cache, &db](const httplib::Request& request, httplib::Response& response) {
            const auto id = number(request, "scan_id");
            const auto offset = number(request, "offset", 0);
            const bool single_group = request.has_param("group");
            const auto group = number(request, "group", 0);
            if (!id || !offset || !group)
                return respond(response, type_matching_error("Invalid scan or page identifier"), 400);
            const auto scan = cache->get(*id);
            if (!scan)
                return respond(response, type_matching_error("Scan expired; run the duplicate scan again"), 409);
            if (auto current = services::check_duplicate_scan(db, *scan, request.is_connection_closed); !current)
                return respond(response, type_matching_error(current.error().format_message()), 409);
            if (single_group)
            {
                if (*group >= scan->groups.size() || *offset >= scan->groups[*group].members.size())
                    return respond(response, type_matching_error("Invalid group member page"), 400);
                return respond(response, {{"ok", true}, {"group", group_page(*scan, *group, *offset)}});
            }
            if (*offset != 0 && *offset >= scan->groups.size())
                return respond(response, type_matching_error("Invalid group page"), 400);
            respond(response, scan_page(*scan, *id, *offset));
        });
}

}  // namespace kforge::api
