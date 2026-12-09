#pragma once

#include "core/repo/repositories.h"
#include "interface/service/library/footprint_resolver.h"

#include <memory>
#include <nlohmann/json_fwd.hpp>

namespace kforge::storage
{
class Database;
}

namespace kforge::api
{

struct SymbolPageRequest
{
    storage::SymbolQueryFilter filter;
    int64_t limit{100};
    int64_t offset{};
    std::string locate_id;
    bool issue_only{};
    std::string issue_type;
    bool include_facets{};
    bool ids_only{};
};

struct VerifySymbolSelectionRequest
{
    storage::SymbolQueryFilter filter;
    std::vector<core::Uuid> ids;
    std::string anchor_id;
    bool issue_only{};
    std::string issue_type;
};

bool is_valid_symbol_sort_by(std::string_view value);

util::Result<VerifySymbolSelectionRequest> parse_verify_symbol_selection(const nlohmann::json& body);

class SymbolPageReader
{
public:
    explicit SymbolPageReader(storage::Database& db) : db_(db) {}

    util::Result<nlohmann::json> read(const SymbolPageRequest& request);
    util::Result<nlohmann::json> verify(const VerifySymbolSelectionRequest& request);

private:
    util::Result<std::shared_ptr<const services::Snapshot>> snapshot(const storage::DbSession& session,
                                                                    int64_t revision);

    storage::Database& db_;
    // The database session also serializes access to this immutable cache.
    int64_t cached_revision_{-1};
    std::shared_ptr<const services::Snapshot> cached_snapshot_;
};

}  // namespace kforge::api
