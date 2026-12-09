#pragma once

#include <string>
#include <vector>

#include "util/error.h"
#include "correspondence/checker.h"

namespace kforge::storage { class Database; }

namespace kforge::services {

/// Scope and diagnostic options for correspondence checking.
struct CheckOptions {
    std::string component_library_id;
    std::string library_id;
    bool include_orphans{false};
};

/// Runs correspondence checks and heuristic matching using relationship tables.
class CorrespondenceService {
public:
    explicit CorrespondenceService(storage::Database* db);

    /// Check symbols (and optionally orphan footprints/models) using the unified resolver.
    util::Result<std::vector<correspondence::Issue>> check_all(const CheckOptions& options = {});

    /// Run heuristic name+pin matching and return suggestions.
    util::Result<std::vector<correspondence::MatchSuggestion>> suggest_matches();

    /// Suggest Top-N footprint matches for a single symbol (lazy, per-symbol).
    util::Result<std::vector<correspondence::MatchSuggestion>> suggest_matches_for(
        const core::Uuid& symbol_id, size_t top_n = 10);

    /// Attempt to auto-link symbols to footprints based on heuristics.
    /// Actually writes matches to the relationship tables.

private:
    storage::Database* db_;
};

}  // namespace kforge::services
