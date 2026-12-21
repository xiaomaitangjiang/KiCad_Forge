#include "interface/service/correspondence/service.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <unordered_set>

#include "classifier/matching_regex.h"
#include "core/db/database.h"
#include "core/db/source_key.h"
#include "core/repo/repositories.h"
#include "correspondence/checker.h"
#include "correspondence/footprint_matching.h"
#include "interface/service/library/footprint_resolver.h"
#include "interface/service/library/symbol_issues.h"

namespace kforge::services {

namespace {

std::shared_ptr<const correspondence::FootprintMatchingSnapshot> resolve_matching_snapshot(
    const correspondence::FootprintMatchingSnapshot* override_snapshot) {
    if (override_snapshot) {
        return std::shared_ptr<const correspondence::FootprintMatchingSnapshot>(
            override_snapshot, [](const correspondence::FootprintMatchingSnapshot*) {});
    }
    if (auto current = correspondence::FootprintMatchingStore::instance().current_snapshot()) {
        return current;
    }
    static auto fallback = []() {
        auto compiled = correspondence::FootprintMatchingSnapshot::compile(
            correspondence::FootprintMatchingConfig{});
        return compiled ? *compiled : std::shared_ptr<const correspondence::FootprintMatchingSnapshot>{};
    }();
    return fallback;
}

std::string normalize_dir_prefix(const std::string& raw) {
    if (raw.empty()) return {};
    auto key = storage::source_key(path_from_utf8(raw));
    if (!key.empty() && key.back() != '/') key.push_back('/');
    return key;
}

correspondence::FootprintIndex build_footprint_index(
    const Snapshot& snapshot,
    const std::vector<storage::ComponentLibraryRepository::ComponentLibrary>& packages) {
    std::vector<std::pair<std::string, std::string>> pkg_prefixes;
    pkg_prefixes.reserve(packages.size());
    for (const auto& pkg : packages) {
        auto prefix = normalize_dir_prefix(pkg.footprint_path);
        if (!prefix.empty()) pkg_prefixes.emplace_back(std::move(prefix), pkg.id);
    }

    std::vector<correspondence::FootprintIndex::Entry> entries;
    entries.reserve(snapshot.footprints.size());
    for (const auto& fp : snapshot.footprints) {
        const auto lib_name = snapshot.library_of(fp);
        const auto canonical_ref = lib_name.empty() ? fp.name() : (lib_name + ":" + fp.name());
        std::string pkg_id;
        if (!pkg_prefixes.empty() && !fp.library_path().empty()) {
            const auto fp_key = !fp.source_key().empty()
                                    ? fp.source_key()
                                    : storage::source_key(path_from_utf8(fp.library_path()));
            for (const auto& [prefix, id] : pkg_prefixes) {
                if (fp_key.starts_with(prefix)) {
                    pkg_id = id;
                    break;
                }
            }
        }
        entries.push_back({
            fp,
            lib_name,
            canonical_ref,
            std::move(pkg_id),
            fp.pad_count(),
        });
    }

    correspondence::FootprintIndex index;
    index.build(std::move(entries));
    return index;
}

std::string join_reasons(const std::vector<std::string>& reasons) {
    std::string out;
    for (std::size_t i = 0; i < reasons.size(); ++i) {
        if (i > 0) out += ", ";
        out += reasons[i];
    }
    return out;
}

}  // namespace

CorrespondenceService::CorrespondenceService(storage::Database* db) : db_(db) {}

util::Result<std::vector<correspondence::Issue>> CorrespondenceService::check_all(
    const CheckOptions& options) {
    std::vector<storage::CheckSymbolRow> rows;
    Snapshot snapshot;

    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            const storage::SymbolScope scope{
                .component_library_id = options.component_library_id,
                .library_id = options.library_id,
            };
            if (auto valid = scope.validate(snap); !valid)
                return std::unexpected(valid.error());

            storage::SymbolRepository sr(snap);
            auto loaded_rows = sr.find_for_check(scope);
            if (!loaded_rows) return std::unexpected(loaded_rows.error());
            auto loaded_snapshot = load_snapshot_light_data(snap);
            if (!loaded_snapshot) return std::unexpected(loaded_snapshot.error());

            rows = std::move(*loaded_rows);
            snapshot = std::move(*loaded_snapshot);
            return {};
        });
    if (!read_res) return std::unexpected(read_res.error());
    // 建索引、检查与文件 stat 全部移出读事务
    build_snapshot_indices(snapshot);

    FileCheckContext files;
    std::vector<correspondence::Issue> issues;
    std::unordered_set<core::Uuid> referenced_footprints;

    for (const auto& row : rows) {
        const auto& sym = row.symbol;
        const auto resolution = resolve_symbol(sym, snapshot, files);
        if (!resolution.footprint_id.empty()) {
            referenced_footprints.insert(resolution.footprint_id);
        }
        const auto classified = classify_symbol_issues(sym, resolution);
        for (const auto& item : classified) {
            correspondence::Issue issue;
            issue.severity = item.severity;
            issue.type = item.legacy_type;
            issue.entity_kind = "symbol";
            issue.entity_id = sym.id();
            issue.entity_name = sym.name();
            issue.library_id = sym.library_id();
            issue.library_name = row.library_name;
            issue.component_library_id = row.component_library_id;
            issue.issue_code = item.code;
            issue.message = item.message;
            issue.suggested_fix = item.suggested_fix;
            issues.push_back(std::move(issue));
        }
    }

    if (options.include_orphans) {
        for (const auto& link : snapshot.symbol_links) {
            if (!link.footprint_id.empty()) referenced_footprints.insert(link.footprint_id);
        }
        for (const auto& fp : snapshot.footprints) {
            if (!referenced_footprints.contains(fp.id())) {
                correspondence::Issue issue;
                issue.severity = correspondence::Issue::Severity::Info;
                issue.type = correspondence::Issue::Type::OrphanFootprint;
                issue.entity_kind = "footprint";
                issue.entity_id = fp.id();
                issue.entity_name = fp.name();
                issue.library_name = snapshot.library_of(fp);
                issue.issue_code = issue_code::kOrphanFootprint;
                issue.message = "Footprint '" + fp.name() + "' is not referenced by any symbol";
                issue.suggested_fix = "Link to a symbol or remove if unused";
                issues.push_back(std::move(issue));
            }
        }

        std::unordered_set<core::Uuid> linked_models;
        for (const auto& [fp_id, model_ids] : snapshot.model_links) {
            for (const auto& mid : model_ids) linked_models.insert(mid);
        }
        for (const auto& model : snapshot.models) {
            if (!linked_models.contains(model.id())) {
                const auto path_str = path_to_utf8(model.file_path());
                correspondence::Issue issue;
                issue.severity = correspondence::Issue::Severity::Info;
                issue.type = correspondence::Issue::Type::OrphanModel;
                issue.entity_kind = "model";
                issue.entity_id = model.id();
                issue.entity_name = path_str;
                issue.issue_code = issue_code::kOrphanModel;
                issue.message = "3D model '" + path_str + "' is not referenced by any footprint";
                issue.suggested_fix = "Link to a footprint or remove if unused";
                issues.push_back(std::move(issue));
            }
        }
    }

    return issues;
}

util::Result<std::vector<correspondence::MatchSuggestion>>
CorrespondenceService::suggest_matches(
    const AutoMatchOptions& options,
    const correspondence::FootprintMatchingSnapshot* snapshot_override) {
    auto matching_snapshot = resolve_matching_snapshot(snapshot_override);
    if (!matching_snapshot) {
        return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
            "Footprint matching snapshot unavailable"));
    }

    std::vector<storage::MatchingSymbolRow> rows;
    Snapshot catalog;
    std::vector<storage::ComponentLibraryRepository::ComponentLibrary> packages;
    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            const storage::SymbolScope scope{
                .component_library_id = options.component_library_id,
                .library_id = options.library_id,
            };
            if (auto valid = scope.validate(snap); !valid)
                return std::unexpected(valid.error());

            storage::SymbolRepository sr(snap);
            auto loaded_rows = sr.find_for_footprint_matching(scope);
            if (!loaded_rows) return std::unexpected(loaded_rows.error());
            auto loaded_catalog = load_snapshot_light_data(snap);
            if (!loaded_catalog) return std::unexpected(loaded_catalog.error());
            auto loaded_packages = storage::ComponentLibraryRepository(snap).find_all();
            if (!loaded_packages) return std::unexpected(loaded_packages.error());

            rows = std::move(*loaded_rows);
            catalog = std::move(*loaded_catalog);
            packages = std::move(*loaded_packages);
            return {};
        });
    if (!read_res) return std::unexpected(read_res.error());
    // 建索引、匹配与文件 stat 全部移出读事务
    build_snapshot_indices(catalog);

    const auto fp_index = build_footprint_index(catalog, packages);
    FileCheckContext files;
    classifier::RegexSession regex_session;

    std::vector<correspondence::MatchSuggestion> suggestions;
    for (const auto& row : rows) {
        const auto& sym = row.symbol;
        if (core::is_exempt_from_footprint_check(sym)) continue;

        // 已有可用封装的符号跳过自动匹配
        const auto existing = resolve_symbol(sym, catalog, files);
        if (existing.status == FootprintStatus::Available) continue;

        const auto candidates = correspondence::evaluate_symbol_footprint_matches(
            sym, row.component_library_id, fp_index, *matching_snapshot, regex_session,
            options.min_score);
        if (candidates.empty()) continue;

        // 优先选择物理文件真实可用的最高分候选
        std::optional<correspondence::MatchSuggestion> chosen;
        for (const auto& cand : candidates) {
            const auto& entry = fp_index.entries()[cand.footprint_index];
            const auto fp_res = inspect_footprint(entry.footprint, catalog, files, false);
            if (fp_res.status != FootprintStatus::Available) continue;

            correspondence::MatchSuggestion s;
            s.symbol_id = sym.id();
            s.symbol_name = sym.name();
            s.library_id = sym.library_id();
            s.library_name = row.library_name;
            s.component_library_id = row.component_library_id;
            s.pin_count = sym.pin_count();
            s.footprint_id = entry.footprint.id();
            s.footprint_name = entry.footprint.name();
            s.footprint_ref = entry.canonical_ref;
            s.pad_count = entry.pad_count;
            s.score = cand.score;
            s.matched_rule_id = cand.matched_rule_id;
            s.reasons = cand.reasons;
            s.reason = join_reasons(cand.reasons);
            s.footprint_status = to_string(fp_res.status);
            s.locked = row.locked;
            chosen = std::move(s);
            break;
        }
        if (chosen) suggestions.push_back(std::move(*chosen));
    }

    std::sort(suggestions.begin(), suggestions.end(),
              [](const correspondence::MatchSuggestion& a,
                 const correspondence::MatchSuggestion& b) {
                  if (std::abs(a.score - b.score) > 1e-9) return a.score > b.score;
                  if (a.symbol_name != b.symbol_name) return a.symbol_name < b.symbol_name;
                  return a.symbol_id < b.symbol_id;
              });

    if (options.limit > 0 && suggestions.size() > options.limit) {
        suggestions.resize(options.limit);
    }
    return suggestions;
}

util::Result<std::vector<correspondence::MatchSuggestion>>
CorrespondenceService::suggest_matches_for(
    const core::Uuid& symbol_id, size_t top_n,
    const correspondence::FootprintMatchingSnapshot* snapshot_override) {
    auto matching_snapshot = resolve_matching_snapshot(snapshot_override);
    if (!matching_snapshot) {
        return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
            "Footprint matching snapshot unavailable"));
    }

    std::optional<core::Symbol> sym;
    std::string symbol_pkg_id;
    Snapshot catalog;
    std::vector<storage::ComponentLibraryRepository::ComponentLibrary> packages;
    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            storage::SymbolRepository sr(snap);
            auto loaded_sym = sr.find_by_id(symbol_id);
            if (!loaded_sym) return std::unexpected(loaded_sym.error());
            auto loaded_catalog = load_snapshot_light_data(snap);
            if (!loaded_catalog) return std::unexpected(loaded_catalog.error());
            auto loaded_packages = storage::ComponentLibraryRepository(snap).find_all();
            if (!loaded_packages) return std::unexpected(loaded_packages.error());
            auto loaded_libs = storage::LibraryRepository(snap).find_all();
            if (!loaded_libs)
                return std::unexpected(loaded_libs.error());
            for (const auto& lib : *loaded_libs) {
                if (lib.id == loaded_sym->library_id()) {
                    symbol_pkg_id = lib.component_library_id;
                    break;
                }
            }

            sym = std::move(*loaded_sym);
            catalog = std::move(*loaded_catalog);
            packages = std::move(*loaded_packages);
            return {};
        });
    if (!read_res) return std::unexpected(read_res.error());
    build_snapshot_indices(catalog);

    const auto fp_index = build_footprint_index(catalog, packages);
    FileCheckContext files;
    classifier::RegexSession regex_session;

    // 单符号查找使用略宽容阈值（0.30），方便展示候选
    const double threshold = std::min(0.30, matching_snapshot->config().settings.min_score);
    const auto candidates = correspondence::evaluate_symbol_footprint_matches(
        *sym, symbol_pkg_id, fp_index, *matching_snapshot, regex_session, threshold, top_n);

    std::vector<correspondence::MatchSuggestion> out;
    out.reserve(candidates.size());
    for (const auto& cand : candidates) {
        const auto& entry = fp_index.entries()[cand.footprint_index];
        const auto fp_res = inspect_footprint(entry.footprint, catalog, files, false);
        correspondence::MatchSuggestion s;
        s.symbol_id = sym->id();
        s.symbol_name = sym->name();
        s.pin_count = sym->pin_count();
        s.footprint_id = entry.footprint.id();
        s.footprint_name = entry.footprint.name();
        s.footprint_ref = entry.canonical_ref;
        s.pad_count = entry.pad_count;
        s.score = cand.score;
        s.matched_rule_id = cand.matched_rule_id;
        s.reasons = cand.reasons;
        s.reason = join_reasons(cand.reasons);
        s.footprint_status = to_string(fp_res.status);
        out.push_back(std::move(s));
    }
    return out;
}

util::Result<std::vector<correspondence::MatchSuggestion>>
CorrespondenceService::preview_sample_matches(
    const core::Symbol& sample,
    const correspondence::FootprintMatchingSnapshot* snapshot_override,
    size_t top_n) {
    auto matching_snapshot = resolve_matching_snapshot(snapshot_override);
    if (!matching_snapshot) {
        return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
            "Footprint matching snapshot unavailable"));
    }

    Snapshot catalog;
    std::vector<storage::ComponentLibraryRepository::ComponentLibrary> packages;
    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            auto loaded_catalog = load_snapshot_light_data(snap);
            if (!loaded_catalog) return std::unexpected(loaded_catalog.error());
            auto loaded_packages = storage::ComponentLibraryRepository(snap).find_all();
            if (!loaded_packages) return std::unexpected(loaded_packages.error());
            catalog = std::move(*loaded_catalog);
            packages = std::move(*loaded_packages);
            return {};
        });
    if (!read_res) return std::unexpected(read_res.error());
    build_snapshot_indices(catalog);

    const auto fp_index = build_footprint_index(catalog, packages);
    FileCheckContext files;
    classifier::RegexSession regex_session;

    const auto candidates = correspondence::evaluate_symbol_footprint_matches(
        sample, "", fp_index, *matching_snapshot, regex_session, std::nullopt, top_n);

    std::vector<correspondence::MatchSuggestion> out;
    out.reserve(candidates.size());
    for (const auto& cand : candidates) {
        const auto& entry = fp_index.entries()[cand.footprint_index];
        const auto fp_res = inspect_footprint(entry.footprint, catalog, files, false);
        correspondence::MatchSuggestion s;
        s.symbol_id = sample.id();
        s.symbol_name = sample.name();
        s.pin_count = sample.pin_count();
        s.footprint_id = entry.footprint.id();
        s.footprint_name = entry.footprint.name();
        s.footprint_ref = entry.canonical_ref;
        s.pad_count = entry.pad_count;
        s.score = cand.score;
        s.matched_rule_id = cand.matched_rule_id;
        s.reasons = cand.reasons;
        s.reason = join_reasons(cand.reasons);
        s.footprint_status = to_string(fp_res.status);
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace kforge::services
