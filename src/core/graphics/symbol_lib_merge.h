#pragma once

#include "core/graphics/symbol_scene_parser.h"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kforge::graphics {

struct SymbolConflict {
    std::string name;
    std::string kind;  // "both_modified" | "modify_delete" | "both_added"
    std::optional<std::string> ours_source;
    std::optional<std::string> theirs_source;
};

struct SymbolLibMergeResult {
    int auto_merged_count{0};
    std::vector<SymbolConflict> conflicts;
    std::optional<std::string> merged_content;
};

SymbolLibMergeResult merge_symbol_libraries(
    std::optional<std::string_view> base_content,
    std::optional<std::string_view> ours_content,
    std::optional<std::string_view> theirs_content,
    const std::map<std::string, std::string, std::less<>>& resolutions = {},
    const Checkpoint& check = {});

}  // namespace kforge::graphics
