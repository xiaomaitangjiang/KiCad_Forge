#pragma once
#include "core/graphics/scene.h"

namespace kforge::graphics {
Scene footprint_scene(std::string_view source, const Checkpoint& check = {});
}
