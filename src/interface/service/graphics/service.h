#pragma once

#include "core/graphics/svg_renderer.h"

namespace kforge::storage { class Database; }

namespace kforge::services::graphics {

enum class Operation { Symbol, Footprint, SymbolDiff, FootprintDiff, LibraryDiff, Extract, LibraryMerge };
nlohmann::json execute(storage::Database& database, Operation operation,
                       const nlohmann::json& request, const kforge::graphics::Checkpoint& check = {});

}
