#include "core/io/sexpr/ast/sexpr_ast.h"
#include "core/io/sexpr/token/tokenizer.h"

#include <algorithm>

namespace kforge::sexpr {

std::string_view AstNode::head() const {
    if (kind != Kind::List || children.empty() || children.front().kind != Kind::Atom)
        return {};
    return children.front().token;
}

const AstNode* AstNode::find(std::string_view key) const {
    auto match = std::ranges::find_if(children, [key](const AstNode& node) { return node.head() == key; });
    return match == children.end() ? nullptr : &*match;
}

std::string AstNode::value(size_t position) const {
    if (position >= children.size()) return {};
    const auto& node = children[position];
    if (node.kind != Kind::String) return std::string(node.token);
    std::string value;
    value.reserve(node.token.size());
    for (size_t i = 0; i < node.token.size(); ++i) {
        char character = node.token[i];
        if (character == '\\' && i + 1 < node.token.size()) {
            switch (node.token[i + 1]) {
            case 'n': value += '\n'; ++i; continue;
            case 'r': value += '\r'; ++i; continue;
            case 't': value += '\t'; ++i; continue;
            case '\\': case '"': value += node.token[++i]; continue;
            }
        }
        value += character;
    }
    return value;
}

std::string_view AstNode::slice(std::string_view source) const {
    return source.substr(start, end - start);
}

AstNode parse_ast(std::string_view source, const Checkpoint& check) {
    const auto input = source.starts_with("\xef\xbb\xbf") ? source.substr(3) : source;
    Tokenizer tokenizer(input);
    size_t count = 0;
    auto next = [&] {
        if ((++count % 1024) == 0 && check) check();
        auto token = tokenizer.next();
        if (!token) throw AstError(token.error().format_message());
        return *token;
    };
    size_t nodes = 0;
    auto parse = [&](auto&& self, Token token, unsigned depth) -> AstNode {
        if (++nodes > 500'000 || depth > 64)
            throw AstError("S-expression exceeds its node or nesting limit", true);
        if (token.type == TokenType::Eof || token.type == TokenType::RParen)
            throw AstError("Expected an S-expression");
        const auto offset = static_cast<size_t>(token.text.data() - source.data());
        if (token.type == TokenType::Atom)
            return {AstNode::Kind::Atom, token.text, offset, offset + token.text.size(), {}};
        if (token.type == TokenType::String)
            return {AstNode::Kind::String, token.text, offset - 1, offset + token.text.size() + 1, {}};

        AstNode node{AstNode::Kind::List, {}, offset, offset, {}};
        auto child = next();
        for (; child.type != TokenType::RParen; child = next())
            node.children.push_back(self(self, child, depth + 1));
        node.end = static_cast<size_t>(child.text.data() - source.data()) + 1;
        return node;
    };
    auto root = parse(parse, next(), 1);
    if (root.kind != AstNode::Kind::List || next().type != TokenType::Eof)
        throw AstError("Expected exactly one S-expression root");
    return root;
}

}
