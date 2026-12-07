#pragma once

#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace kforge::sexpr {

using Checkpoint = std::function<void()>;

struct AstError : std::runtime_error {
    bool limit;
    explicit AstError(std::string message, bool exceeded = false)
        : std::runtime_error(std::move(message)), limit(exceeded) {}
};

// Token text and source offsets borrow the input passed to parse_ast.
struct AstNode {
    enum class Kind { List, Atom, String };
    Kind kind;
    std::string_view token;
    size_t start;
    size_t end;
    std::vector<AstNode> children;

    std::string_view head() const;
    const AstNode* find(std::string_view key) const;
    std::string value(size_t position) const;
    std::string_view slice(std::string_view source) const;
};

AstNode parse_ast(std::string_view source, const Checkpoint& check = {});

}
