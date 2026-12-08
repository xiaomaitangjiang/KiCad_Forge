#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/db/database.h"
#include "core/repo/repositories.h"

namespace kforge::services
{

struct DuplicateGroup
{
    std::string evidence;
    std::string key;
    std::vector<std::size_t> members;
    std::set<std::string> differences;
};

struct DuplicateScan
{
    storage::SymbolScope scope;
    std::int64_t data_revision{};
    std::size_t unchecked_count{};
    std::vector<storage::DuplicateSymbolRow> rows;
    std::vector<DuplicateGroup> groups;
    std::map<std::filesystem::path, std::optional<std::string>> file_digests;
};

using ScanCancelled = std::function<bool()>;

util::Result<DuplicateScan> scan_duplicate_symbols(storage::Database& db,
    const storage::SymbolScope& scope, const ScanCancelled& cancelled = {});
util::Result<void> check_duplicate_scan(storage::Database& db, const DuplicateScan& scan,
    const ScanCancelled& cancelled = {});

}  // namespace kforge::services
