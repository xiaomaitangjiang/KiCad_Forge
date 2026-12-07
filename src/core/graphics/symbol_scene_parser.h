#pragma once

#include "core/graphics/scene.h"

namespace kforge::graphics {

Scene lookup_symbol_scene(std::string_view source, std::string_view name,
                          bool show_hidden, const Checkpoint& check);

class SymbolLibrary {
public:
    explicit SymbolLibrary(std::string_view source, const Checkpoint& check = {});
    SymbolLibrary(const SymbolLibrary&) = delete;
    SymbolLibrary& operator=(const SymbolLibrary&) = delete;

    Scene scene(std::string_view name, bool show_hidden = false, const Checkpoint& check = {}) const;
    std::string extract(std::string_view name) const;
    std::string parent(std::string_view name) const;
    std::string_view version() const;
    const std::map<std::string, const AstNode*, std::less<>>& symbols() const { return symbols_; }

private:
    std::vector<const AstNode*> ancestors(std::string_view name) const;
    std::string_view source_;
    AstNode root_;
    std::map<std::string, const AstNode*, std::less<>> symbols_;
    std::map<const AstNode*, const AstNode*> parents_;
};

}
