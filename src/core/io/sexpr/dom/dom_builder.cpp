#include "dom_builder.h"
#include "util/error.h"

namespace kforge::sexpr
{

using Kind = util::Error::Kind;

util::Result<std::unique_ptr<DomNode>> DomBuilder::build(std::string_view input)
{
    auto root = std::make_unique<DomNode>("__root__");

    size_t offset = 0;
    while (offset < input.size())
    {
        // Find the next '('
        size_t paren = input.find('(', offset);
        if (paren == std::string_view::npos)
        {
            break;
        }

        // Parse the form starting at '('
        auto node_result = parse_one(input.substr(paren));
        if (!node_result)
        {
            return std::unexpected(node_result.error());
        }

        root->add_child(std::move(*node_result));

        // Advance past this form by counting parens
        int depth = 0;
        size_t i = paren;
        bool in_string = false;
        while (i < input.size())
        {
            char c = input[i];
            if (in_string)
            {
                if (c == '"')
                {
                    in_string = false;
                }
                else if (c == '\\' && i + 1 < input.size())
                {
                    i++;
                }
            }
            else
            {
                if (c == '"')
                {
                    in_string = true;
                }
                else if (c == '(')
                {
                    depth++;
                }
                else if (c == ')')
                {
                    depth--;
                    if (depth == 0)
                    {
                        i++;
                        break;
                    }
                }
            }
            i++;
        }
        offset = i;
    }

    return root;
}

util::Result<std::unique_ptr<DomNode>> DomBuilder::parse_one(std::string_view input)
{
    Tokenizer tz(input);

    auto tok_result = tz.next();
    if (!tok_result)
    {
        return std::unexpected(tok_result.error());
    }
    if (tok_result->type == TokenType::Eof)
    {
        return std::unexpected(util::Error::make<Kind::ParseError>("empty input"));
    }
    if (tok_result->type != TokenType::LParen)
    {
        return std::unexpected(util::Error::make<Kind::ParseError>("expected '('", tok_result->line,
                                                                   tok_result->column));
    }

    return parse_node(tz, 1);
}

util::Result<std::unique_ptr<DomNode>> DomBuilder::parse_import(std::string_view input)
{
    DomBuilder projected;
    projected.import_fields_only_ = true;
    return projected.parse_one(input);
}

// Keep the first footprint child: legacy module names may live in its atom.
static bool unused_import_child(const DomNode& parent, std::string_view type)
{
    if (parent.type() == "symbol")
        return type != "property" && type != "symbol" && type != "pin" && type != "extends" &&
               type != "power" && type != "in_bom" && type != "on_board" &&
               type != "exclude_from_sim";
    if (parent.type() == "property")
        return true;
    if ((parent.type() == "footprint" || parent.type() == "module") && !parent.children().empty())
        return type != "pad" && type != "model" && type != "model_3d" && type != "attr";
    return false;
}

util::Result<std::unique_ptr<DomNode>> DomBuilder::parse_node(Tokenizer& tz, unsigned depth, const DomNode* parent)
{
    // Read the type name (first atom after '(') — zero-copy into source
    auto type_tok = tz.next();
    if (!type_tok)
    {
        return std::unexpected(type_tok.error());
    }
    if (type_tok->type != TokenType::Atom && type_tok->type != TokenType::String)
    {
        return std::unexpected(util::Error::make<Kind::ParseError>(
            "expected type name after '('", type_tok->line, type_tok->column));
    }

    if (import_fields_only_)
    {
        if (depth > Tokenizer::max_import_depth)
            return std::unexpected(util::Error::make<Kind::ParseError>("import nesting limit exceeded"));
        if (parent && unused_import_child(*parent, type_tok->text))
        {
            if (auto skipped = tz.skip_list(depth); !skipped)
                return std::unexpected(skipped.error());
            return nullptr;
        }
    }
    auto node = std::make_unique<DomNode>(type_tok->text);

    // KiCad: these node types have a name/number as the first atom after the type.
    // name/number 也算：形如 (name "IN+" (effects ...)) 的节点若把 "IN+" 当成
    // 待配对的键，后面的 (effects ...) 就会被改写成 "IN+:effects"，
    // 名字本身反而丢失（pin 的名字/编号就是这么丢的）。
    bool has_name_atom =
        (node->type() == "symbol" || node->type() == "pin" || node->type() == "footprint"
         || node->type() == "pad" || node->type() == "model"
         || node->type() == "name" || node->type() == "number");
    if (has_name_atom)
    {
        auto name_tok = tz.next();
        if (!name_tok)
        {
            return std::unexpected(name_tok.error());
        }
        if (name_tok->type == TokenType::Atom || name_tok->type == TokenType::String)
        {
            node->set_atom(name_tok->text);
        }
        else if (name_tok->type == TokenType::LParen)
        {
            // No name atom — parse as child
            auto child = parse_node(tz, depth + 1, node.get());
            if (!child)
            {
                return std::unexpected(child.error());
            }
            if (*child) node->add_child(std::move(*child));
        }
        else if (name_tok->type == TokenType::RParen)
        {
            return node;  // Empty symbol node
        }
    }

    // Parse remaining children
    auto result = parse_children(tz, *node, depth);
    if (!result)
    {
        return std::unexpected(result.error());
    }

    return node;
}

util::Result<void> DomBuilder::parse_children(Tokenizer& tz, DomNode& node, unsigned depth)
{
    std::string_view pending_key{};

    while (true)
    {
        auto tok_result = tz.next();
        if (!tok_result)
        {
            return std::unexpected(tok_result.error());
        }
        auto& tok = *tok_result;

        switch (tok.type)
        {
            case TokenType::RParen:
                if (!pending_key.empty())
                {
                    // For (name "VALUE") / (type input) — store as atom, not property
                    if (node.type() == "property")
                    {
                        node.add_property(pending_key, {});
                    }
                    else if (!node.is_atom())
                    {
                        // 第一个 atom 已经是名字/编号时不再覆盖（(pin input line)
                        // 这类落单的键不能把电气类型顶掉）
                        node.set_atom(pending_key);
                    }
                    pending_key = {};
                }
                return {};

            case TokenType::LParen:
            {
                auto child = parse_node(tz, depth + 1, &node);
                if (!child)
                {
                    return std::unexpected(child.error());
                }
                if (!*child)
                {
                    pending_key = {};
                    break;
                }
                if (!pending_key.empty())
                {
                    (*child)->set_type(std::string(pending_key) + ":" + std::string((*child)->type()));
                    pending_key = {};
                }
                node.add_child(std::move(*child));
                break;
            }

            case TokenType::Atom:
            case TokenType::String:
            {
                if (pending_key.empty())
                {
                    pending_key = tok.text;
                }
                else
                {
                    node.add_property(pending_key, tok.text);
                    pending_key = {};
                }
                break;
            }

            case TokenType::Eof:
                return std::unexpected(util::Error::make<Kind::ParseError>(
                    "unexpected end of input, missing ')'", tok.line, tok.column));
        }
    }
}

}  // namespace kforge::sexpr
