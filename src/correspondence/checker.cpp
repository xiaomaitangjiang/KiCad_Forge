#include "correspondence/checker.h"

#include <algorithm>
#include <cctype>
#include <unordered_set>
#include <vector>

namespace kforge::correspondence {

namespace {
// 编辑距离至少是长度差，因此相似度不会超过这个上界。
// 用于在真正跑 DP 前跳过不可能达到阈值/不可能刷新最优的候选。
double similarity_upper_bound(const std::string& a, const std::string& b) {
    const size_t max_len = std::max(a.size(), b.size());
    if (max_len == 0) return 0.0;
    const size_t diff = a.size() > b.size() ? a.size() - b.size() : b.size() - a.size();
    return 1.0 - static_cast<double>(diff) / static_cast<double>(max_len);
}
}  // namespace

int CorrespondenceChecker::levenshtein_distance(const std::string& a,
                                                 const std::string& b) {
    // 只保留上一行/当前行：自动匹配一次要跑 2000×1000 对，
    // 逐对分配 (m+1)×(n+1) 矩阵会把这步拖到几十秒。
    // thread_local 复用缓冲区，避免每对再次分配。
    const size_t m = a.size(), n = b.size();
    thread_local std::vector<int> prev_row;
    thread_local std::vector<int> curr_row;
    if (prev_row.size() < n + 1) prev_row.resize(n + 1);
    if (curr_row.size() < n + 1) curr_row.resize(n + 1);

    for (size_t j = 0; j <= n; j++) prev_row[j] = static_cast<int>(j);

    for (size_t i = 1; i <= m; i++) {
        curr_row[0] = static_cast<int>(i);
        const unsigned char ca =
            static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a[i - 1])));
        for (size_t j = 1; j <= n; j++) {
            const unsigned char cb =
                static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b[j - 1])));
            const int cost = (ca == cb) ? 0 : 1;
            curr_row[j] = std::min({prev_row[j] + 1,
                                    curr_row[j - 1] + 1,
                                    prev_row[j - 1] + cost});
        }
        std::swap(prev_row, curr_row);
    }
    return prev_row[n];
}

double CorrespondenceChecker::name_similarity(const std::string& a,
                                               const std::string& b) {
    if (a.empty() || b.empty()) return 0.0;
    int dist = levenshtein_distance(a, b);
    size_t max_len = std::max(a.size(), b.size());
    return 1.0 - static_cast<double>(dist) / static_cast<double>(max_len);
}

double CorrespondenceChecker::score_pair(const core::Symbol& sym,
                                         const core::Footprint& fp) {
    double score = name_similarity(sym.name(), fp.name());

    // Boost score if pin/pad counts match
    if (sym.pin_count() > 0 && sym.pin_count() == fp.pad_count()) {
        score = std::min(1.0, score + 0.2);
    }
    return score;
}

std::vector<Issue> CorrespondenceChecker::check(
    const std::vector<core::Symbol>& symbols,
    const std::vector<core::Footprint>& footprints,
    const std::vector<core::Model3D>& models,
    const std::unordered_map<core::Uuid, core::Uuid>& symbol_to_fp,
    const std::unordered_map<core::Uuid, std::vector<core::Uuid>>& fp_to_models) {

    std::vector<Issue> issues;

    // Build index: footprint name → footprint
    std::unordered_map<std::string, const core::Footprint*> fp_by_name;
    for (const auto& fp : footprints) {
        fp_by_name[fp.name()] = &fp;
    }

    // Check each symbol
    for (const auto& sym : symbols) {
        // Skip power and non-PCB symbols
        if (core::is_exempt_from_footprint_check(sym)) continue;

        auto fp_link = symbol_to_fp.find(sym.id());
        bool has_fp = (fp_link != symbol_to_fp.end());

        if (sym.footprint().empty() && !has_fp) {
            // No footprint assigned at all
            Issue issue;
            issue.type = Issue::Type::EmptyFootprintField;
            issue.severity = Issue::Severity::Warning;
            issue.entity_id = sym.id();
            issue.entity_name = sym.name();
            issue.message = "Symbol '" + sym.name() +
                            "' has no footprint assigned";
            issue.suggested_fix = "Assign a footprint or use auto-match";
            issues.push_back(issue);
        } else if (!sym.footprint().empty() && !has_fp &&
                   fp_by_name.find(sym.footprint()) == fp_by_name.end()) {
            // Footprint field set but file not found
            Issue issue;
            issue.type = Issue::Type::MissingFootprint;
            issue.severity = Issue::Severity::Error;
            issue.entity_id = sym.id();
            issue.entity_name = sym.name();
            issue.message = "Symbol '" + sym.name() +
                            "' references footprint '" + sym.footprint() +
                            "' but it was not found in any library";
            issue.suggested_fix = "Create footprint or update symbol property";
            issues.push_back(issue);
        }
    }

    // Check footprints for 3D models
    for (const auto& fp : footprints) {
        auto model_link = fp_to_models.find(fp.id());
        bool has_models = (model_link != fp_to_models.end() &&
                           !model_link->second.empty());

        if (!has_models) {
            Issue issue;
            issue.type = Issue::Type::MissingModel3D;
            issue.severity = Issue::Severity::Info;
            issue.entity_id = fp.id();
            issue.entity_name = fp.name();
            issue.message = "Footprint '" + fp.name() +
                            "' has no 3D model assigned";
            issue.suggested_fix = "Download or create a 3D model";
            issues.push_back(issue);
        }
    }

    // Check for orphan footprints (not linked to any symbol)
    std::unordered_set<core::Uuid> linked_fps;
    for (const auto& [sym_id, fp_id] : symbol_to_fp) {
        linked_fps.insert(fp_id);
    }
    for (const auto& fp : footprints) {
        if (linked_fps.find(fp.id()) == linked_fps.end()) {
            Issue issue;
            issue.type = Issue::Type::OrphanFootprint;
            issue.severity = Issue::Severity::Info;
            issue.entity_id = fp.id();
            issue.entity_name = fp.name();
            issue.message = "Footprint '" + fp.name() +
                            "' is not referenced by any symbol";
            issue.suggested_fix = "Link to a symbol or remove if unused";
            issues.push_back(issue);
        }
    }

    // Check for orphan 3D models
    std::unordered_set<core::Uuid> linked_models;
    for (const auto& [fp_id, model_ids] : fp_to_models) {
        for (const auto& mid : model_ids) {
            linked_models.insert(mid);
        }
    }
    for (const auto& model : models) {
        if (linked_models.find(model.id()) == linked_models.end()) {
            Issue issue;
            issue.type = Issue::Type::OrphanModel;
            issue.severity = Issue::Severity::Info;
            issue.entity_id = model.id();
            issue.entity_name = model.file_path().string();
            issue.message = "3D model '" + model.file_path().string() +
                            "' is not referenced by any footprint";
            issue.suggested_fix = "Link to a footprint or remove if unused";
            issues.push_back(issue);
        }
    }

    return issues;
}

std::vector<MatchSuggestion> CorrespondenceChecker::suggest_matches(
    const std::vector<core::Symbol>& symbols,
    const std::vector<core::Footprint>& footprints) {

    std::vector<MatchSuggestion> suggestions;
    const double SIMILARITY_THRESHOLD = 0.5;

    for (const auto& sym : symbols) {
        if (core::is_exempt_from_footprint_check(sym)) continue;

        // Check if the footprint_ref actually matches an existing footprint
        if (!sym.footprint().empty()) {
            bool found = false;
            for (const auto& fp : footprints) {
                if (fp.name() == sym.footprint()) { found = true; break; }
            }
            if (found) continue;  // Footprint already exists — no need to match
        }

        MatchSuggestion best;
        best.symbol_id = sym.id();
        best.symbol_name = sym.name();
        best.score = 0.0;

        for (const auto& fp : footprints) {
            double possible = similarity_upper_bound(sym.name(), fp.name());
            if (sym.pin_count() > 0 && sym.pin_count() == fp.pad_count())
                possible = std::min(1.0, possible + 0.2);
            // 上界都不足以过阈值 / 不可能超过当前最优：必然不会改变结果。
            if (possible < SIMILARITY_THRESHOLD || possible <= best.score) continue;

            double score = score_pair(sym, fp);

            if (score > best.score) {
                best.footprint_id = fp.id();
                best.footprint_name = fp.name();
                best.score = score;
                if (score > 0.8) {
                    best.reason = "Name and pin count match";
                } else if (score > 0.5) {
                    best.reason = "Partial name match";
                }
            }
        }

        if (best.score >= SIMILARITY_THRESHOLD && !best.footprint_id.empty()) {
            suggestions.push_back(std::move(best));
        }
    }

    // Sort by score descending
    std::sort(suggestions.begin(), suggestions.end(),
              [](const MatchSuggestion& a, const MatchSuggestion& b) {
                  return a.score > b.score;
              });

    return suggestions;
}

std::vector<MatchSuggestion> CorrespondenceChecker::suggest_for_symbol(
    const core::Symbol& sym, const std::vector<core::Footprint>& footprints, size_t top_n) {

    std::vector<MatchSuggestion> suggestions;
    if (core::is_exempt_from_footprint_check(sym)) return suggestions;

    // Per-symbol threshold is more lenient than the batch 0.5 — show candidates
    const double SIMILARITY_THRESHOLD = 0.3;

    for (const auto& fp : footprints) {
        double possible = similarity_upper_bound(sym.name(), fp.name());
        if (sym.pin_count() > 0 && sym.pin_count() == fp.pad_count())
            possible = std::min(1.0, possible + 0.2);
        if (possible < SIMILARITY_THRESHOLD) continue;

        double score = score_pair(sym, fp);
        if (score < SIMILARITY_THRESHOLD) continue;

        MatchSuggestion s;
        s.symbol_id = sym.id();
        s.symbol_name = sym.name();
        s.footprint_id = fp.id();
        s.footprint_name = fp.name();
        s.score = score;
        s.reason = score > 0.8 ? "Name and pin count match" : "Partial name match";
        suggestions.push_back(std::move(s));
    }

    std::sort(suggestions.begin(), suggestions.end(),
              [](const MatchSuggestion& a, const MatchSuggestion& b) {
                  return a.score > b.score;
              });
    if (suggestions.size() > top_n) {
        suggestions.resize(top_n);
    }

    return suggestions;
}

const char* issue_type_to_string(Issue::Type type) {
    switch (type) {
    case Issue::Type::MissingFootprint:    return "Missing Footprint";
    case Issue::Type::MissingModel3D:      return "Missing 3D Model";
    case Issue::Type::EmptyFootprintField: return "No Footprint Assigned";
    case Issue::Type::OrphanModel:         return "Orphan 3D Model";
    case Issue::Type::OrphanFootprint:     return "Orphan Footprint";
    case Issue::Type::PinMismatch:         return "Pin/Pad Mismatch";
    case Issue::Type::NameMismatch:        return "Name Mismatch";
    default: return "Unknown";
    }
}

const char* issue_severity_to_string(Issue::Severity sev) {
    switch (sev) {
    case Issue::Severity::Error:   return "Error";
    case Issue::Severity::Warning: return "Warning";
    case Issue::Severity::Info:    return "Info";
    default: return "Unknown";
    }
}

}  // namespace kforge::correspondence
