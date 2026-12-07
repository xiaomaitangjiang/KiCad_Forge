#pragma once

#include "core/graphics/scene_diff.h"

#include <optional>

namespace kforge::graphics {

struct RenderOptions {
    std::optional<int> unit, body_style;
    std::optional<Box> view_box;
    std::vector<std::string> layers;
    bool show_pad_numbers{true};
};

nlohmann::json render_scene(const Scene& scene, const RenderOptions& options = {},
                            const Checkpoint& check = {});
nlohmann::json render_diff(const Scene* before, const Scene* after, const RenderOptions& options = {},
                           const Checkpoint& check = {});

}
