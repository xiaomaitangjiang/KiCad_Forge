#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "util/error.h"
#include "correspondence/checker.h"

namespace kforge::storage { class Database; }
namespace kforge::correspondence { class FootprintMatchingSnapshot; }

namespace kforge::services {

/// Scope and diagnostic options for correspondence checking.
struct CheckOptions {
    std::string component_library_id;
    std::string library_id;
    bool include_orphans{false};
};

/// Scope and scoring options for rule-driven automatic footprint matching.
struct AutoMatchOptions {
    std::string component_library_id;
    std::string library_id;
    std::size_t limit{200};
    std::optional<double> min_score;
};

/// Runs correspondence checks and rule-based footprint matching.
class CorrespondenceService {
public:
    explicit CorrespondenceService(storage::Database* db);

    /// Check symbols (and optionally orphan footprints/models) using the unified resolver.
    util::Result<std::vector<correspondence::Issue>> check_all(const CheckOptions& options = {});

    /// Run rule-driven footprint matching and return suggestions.
    util::Result<std::vector<correspondence::MatchSuggestion>> suggest_matches(
        const AutoMatchOptions& options = {},
        const correspondence::FootprintMatchingSnapshot* snapshot = nullptr);

    /// Suggest Top-N footprint matches for a single symbol (lazy, per-symbol).
    util::Result<std::vector<correspondence::MatchSuggestion>> suggest_matches_for(
        const core::Uuid& symbol_id, size_t top_n = 10,
        const correspondence::FootprintMatchingSnapshot* snapshot = nullptr);

    /// Preview Top-N footprint matches for an ad-hoc sample symbol against the DB footprints.
    util::Result<std::vector<correspondence::MatchSuggestion>> preview_sample_matches(
        const core::Symbol& sample,
        const correspondence::FootprintMatchingSnapshot* snapshot,
        size_t top_n = 10);

private:
    storage::Database* db_;
};

}  // namespace kforge::services
