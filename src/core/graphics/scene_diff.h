#pragma once

#include "core/graphics/symbol_scene_parser.h"

#include <nlohmann/json.hpp>

namespace kforge::graphics {

enum class Change { Unchanged, Added, Removed, Modified };
struct Match {
    const Primitive* before{};
    const Primitive* after{};
    Change change{};
};

std::vector<Match> compare_items(const std::vector<const Primitive*>& before,
                                 const std::vector<const Primitive*>& after,
                                 bool effective_view, const Checkpoint& check = {});
nlohmann::json summarize(const Scene* before, const Scene* after, const Checkpoint& check = {});
nlohmann::json compare_libraries(const SymbolLibrary* before, const SymbolLibrary* after,
                                bool include_unchanged, bool ignore_kf_id, const Checkpoint& check = {});

}
