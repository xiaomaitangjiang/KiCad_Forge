// HTTP 无关的封装匹配配置适配器：正式路由与测试共用。
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/db/database.h"
#include "correspondence/footprint_matching.h"
#include "interface/service/correspondence/service.h"
#include "util/error.h"
#include "util/logger.h"

namespace kforge::api
{

struct FootprintMatchingStartup
{
    correspondence::FootprintMatchingStore* store;
    std::string configured_path;
    std::string seed_path;
    bool attempted = false;

    FootprintMatchingStartup(correspondence::FootprintMatchingStore& matching_store,
                             std::string path, std::string seed)
        : store(&matching_store), configured_path(std::move(path)), seed_path(std::move(seed)) {}

    util::Result<void> build()
    {
        if (!store || configured_path.empty() || seed_path.empty())
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "Footprint matching startup is not configured"));
        attempted = true;
        auto loaded = store->load(configured_path, seed_path);
        if (!loaded)
            util::log_error{}("Footprint matching config load failed ({}): {}",
                              configured_path, loaded.error().format_message());
        return {};
    }
};

struct FootprintMatchingContext
{
    storage::Database& db;
    correspondence::FootprintMatchingStore& store;
    std::string configured_path;
    std::string seed_path;
};

inline nlohmann::json footprint_matching_get(const FootprintMatchingContext& ctx)
{
    const auto st = ctx.store.status();
    const auto snap = ctx.store.current_snapshot();
    nlohmann::json out = {
        {"ok", true},
        {"loaded", st.loaded},
        {"healthy", st.healthy},
        {"revision", st.revision},
        {"path", st.path.empty() ? ctx.configured_path : st.path},
        {"load_error", st.load_error},
    };
    if (snap)
        out["config"] = correspondence::serialize_footprint_matching_json(snap->config());
    else
        out["config"] = nullptr;
    return out;
}

inline std::pair<int, nlohmann::json> footprint_matching_save(const FootprintMatchingContext& ctx,
                                                              const nlohmann::json& body)
{
    if (!body.is_object() || !body.contains("config") || !body.contains("expected_revision"))
        return {400, {{"ok", false}, {"error", "Expected object with config and expected_revision"}}};
    const auto& rev = body["expected_revision"];
    if (!rev.is_number_integer() || (!rev.is_number_unsigned() && rev.get<std::int64_t>() < 0))
        return {400, {{"ok", false}, {"error", "expected_revision must be a non-negative integer"}}};
    const auto expected_rev = rev.get<std::uint64_t>();

    auto parsed = correspondence::parse_footprint_matching_json(body["config"]);
    if (!parsed)
        return {400, {{"ok", false}, {"error", parsed.error().format_message()}}};

    auto saved = ctx.store.save(ctx.configured_path, std::move(*parsed), expected_rev);
    if (!saved)
    {
        const int code = saved.error().kind() == util::Error::Kind::ValidationError ? 409 : 500;
        return {code, {{"ok", false}, {"error", saved.error().format_message()}}};
    }
    return {200, {{"ok", true}, {"revision", *saved}}};
}

inline std::pair<int, nlohmann::json> footprint_matching_reload(const FootprintMatchingContext& ctx)
{
    auto reloaded = ctx.store.reload(ctx.configured_path, ctx.seed_path);
    auto response = footprint_matching_get(ctx);
    if (!reloaded)
    {
        response["ok"] = false;
        response["error"] = reloaded.error().format_message();
        return {500, std::move(response)};
    }
    return {200, std::move(response)};
}

inline std::pair<int, nlohmann::json> footprint_matching_preview(const FootprintMatchingContext& ctx,
                                                                 const nlohmann::json& body)
{
    if (!body.is_object())
        return {400, {{"ok", false}, {"error", "Expected JSON object"}}};

    std::shared_ptr<const correspondence::FootprintMatchingSnapshot> snap;
    if (body.contains("config") && !body["config"].is_null())
    {
        auto parsed = correspondence::parse_footprint_matching_json(body["config"]);
        if (!parsed)
            return {400, {{"ok", false}, {"error", parsed.error().format_message()}}};
        auto compiled = correspondence::FootprintMatchingSnapshot::compile(std::move(*parsed));
        if (!compiled)
            return {400, {{"ok", false}, {"error", compiled.error().format_message()}}};
        snap = std::move(*compiled);
    }
    else
    {
        auto current = ctx.store.acquire_snapshot();
        if (!current)
            return {500, {{"ok", false}, {"error", current.error().format_message()}}};
        snap = std::move(*current);
    }

    services::CorrespondenceService svc(&ctx.db);
    if (body.contains("sample") && body["sample"].is_object())
    {
        const auto& s = body["sample"];
        core::Symbol sample;
        sample.set_id("preview-sample");
        sample.set_name(s.value("name", std::string()));
        sample.set_default_value(s.value("value", std::string()));
        sample.set_mpn(s.value("mpn", std::string()));
        sample.set_description(s.value("description", std::string()));
        sample.component_type_id = s.value("component_type", std::string());
        if (s.contains("pin_count") && s["pin_count"].is_number_integer())
        {
            const int pins = s["pin_count"].get<int>();
            if (pins > 0) sample.set_property("_pin_count", std::to_string(pins));
        }
        if (s.contains("ki_fp_filters") && s["ki_fp_filters"].is_string())
            sample.set_property("ki_fp_filters", s["ki_fp_filters"].get<std::string>());

        const std::size_t top_n = static_cast<std::size_t>(
            std::clamp(body.value("limit", 10), 1, 50));
        auto matches = svc.preview_sample_matches(sample, snap.get(), top_n);
        if (!matches)
            return {500, {{"ok", false}, {"error", matches.error().format_message()}}};
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& m : *matches)
        {
            arr.push_back({
                {"footprint_id", m.footprint_id},
                {"footprint", m.footprint_name},
                {"footprint_ref", m.footprint_ref},
                {"score", static_cast<int>(m.score * 100.0 + 0.5)},
                {"matched_rule_id", m.matched_rule_id},
                {"reasons", m.reasons},
                {"footprint_status", m.footprint_status},
                {"pad_count", m.pad_count},
            });
        }
        return {200, {{"ok", true}, {"matches", std::move(arr)}}};
    }

    services::AutoMatchOptions opts;
    opts.component_library_id = body.value("component_library_id", std::string());
    opts.library_id = body.value("library_id", std::string());
    opts.limit = static_cast<std::size_t>(std::clamp(body.value("limit", 100), 1, 500));
    if (body.contains("min_score") && body["min_score"].is_number())
        opts.min_score = body["min_score"].get<double>();

    auto matches = svc.suggest_matches(opts, snap.get());
    if (!matches)
    {
        const int code = matches.error().kind() == util::Error::Kind::ValidationError ? 400 : 500;
        return {code, {{"ok", false}, {"error", matches.error().format_message()}}};
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : *matches)
    {
        arr.push_back({
            {"symbol_id", m.symbol_id},
            {"symbol", m.symbol_name},
            {"library_id", m.library_id},
            {"library_name", m.library_name},
            {"component_library_id", m.component_library_id},
            {"pin_count", m.pin_count},
            {"footprint_id", m.footprint_id},
            {"footprint", m.footprint_name},
            {"footprint_ref", m.footprint_ref},
            {"pad_count", m.pad_count},
            {"score", static_cast<int>(m.score * 100.0 + 0.5)},
            {"matched_rule_id", m.matched_rule_id},
            {"reasons", m.reasons},
            {"footprint_status", m.footprint_status},
            {"locked", m.locked},
        });
    }
    return {200, {{"ok", true}, {"matches", std::move(arr)}}};
}

}  // namespace kforge::api
