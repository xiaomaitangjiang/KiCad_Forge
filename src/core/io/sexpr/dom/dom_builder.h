#pragma once

#include <memory>
#include <string_view>

#include "core/io/sexpr/dom/dom.h"
#include "core/io/sexpr/token/tokenizer.h"
#include "util/error.h"

namespace kforge::sexpr {

/// Builds a DomNode tree from a stream of tokens.
///
/// Recursive descent: each '(' starts a new node, ')' closes it.
/// Atoms after the type name become property-value pairs.
class DomBuilder {
public:
    DomBuilder() = default;

    /// Parse a complete source string into a DomNode tree.
    /// Returns the root node (type = "__root__", children = top-level forms).
    util::Result<std::unique_ptr<DomNode>> build(std::string_view input);

    /// Parse a single top-level form from a string.
    /// The returned node's type is the first atom of the form.
    util::Result<std::unique_ptr<DomNode>> parse_one(std::string_view input);

    // Build only the nodes consumed by the import field mappers.
    util::Result<std::unique_ptr<DomNode>> parse_import(std::string_view input);

private:
    bool import_fields_only_{false};
    util::Result<std::unique_ptr<DomNode>> parse_node(Tokenizer& tz, unsigned depth, const DomNode* parent = nullptr);
    util::Result<void> parse_children(Tokenizer& tz, DomNode& node, unsigned depth);
};

}  // namespace kforge::sexpr
