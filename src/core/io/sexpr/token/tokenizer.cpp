#include "core/io/sexpr/token/tokenizer.h"
#include "util/error.h"

#include <cctype>

namespace kforge::sexpr
{

using Kind = util::Error::Kind;

Tokenizer::Tokenizer(std::string_view input) : input_(input), pos_(0), line_(1), column_(1)
{
}

Token Tokenizer::make_token(TokenType type, size_t start, size_t len)
{
    Token tok;
    tok.type = type;
    tok.text = input_.substr(start, len);
    tok.line = line_;
    tok.column = column_;
    return tok;
}

void Tokenizer::skip_whitespace_and_comments()
{
    while (pos_ < input_.size())
    {
        char c = input_[pos_];

        // Whitespace
        if (c == ' ' || c == '\t' || c == '\r')
        {
            column_++;
            pos_++;
            continue;
        }

        // Newline
        if (c == '\n')
        {
            line_++;
            column_ = 1;
            pos_++;
            continue;
        }

        // Line comment (KiCAD uses # for comments in some files)
        if (c == '#')
        {
            while (pos_ < input_.size() && input_[pos_] != '\n')
            {
                pos_++;
            }
            continue;
        }

        break;
    }
}

util::Result<Token> Tokenizer::read_atom()
{
    size_t start = pos_;
    int start_col = column_;

    while (pos_ < input_.size())
    {
        char c = input_[pos_];
        // Atom characters: anything not whitespace, parens, or quotes
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '(' || c == ')' || c == '"')
        {
            break;
        }
        pos_++;
    }

    size_t len = pos_ - start;
    if (len == 0)
    {
        return std::unexpected(
            util::Error::make<Kind::ParseError>("empty atom", line_, start_col));
    }

    auto tok = make_token(TokenType::Atom, start, len);
    column_ += static_cast<int>(len);
    return tok;
}

util::Result<Token> Tokenizer::read_string()
{
    // Skip opening quote
    pos_++;  // skip '"'
    column_++;
    size_t start = pos_;
    int start_col = column_;

    while (pos_ < input_.size())
    {
        char c = input_[pos_];
        if (c == '"')
        {
            size_t len = pos_ - start;
            auto tok = make_token(TokenType::String, start, len);
            pos_++;  // skip closing quote
            column_++;
            return tok;
        }
        if (c == '\\' && pos_ + 1 < input_.size())
        {
            // Escaped character — skip it
            pos_ += 2;
            column_ += 2;
            continue;
        }
        if (c == '\n')
        {
            line_++;
            column_ = 1;
        }
        else
        {
            column_++;
        }
        pos_++;
    }

    return std::unexpected(util::Error::make<Kind::ParseError>("unterminated string", line_, start_col));
}

util::Result<Token> Tokenizer::next()
{
    skip_whitespace_and_comments();

    if (pos_ >= input_.size())
    {
        return Token{.type=TokenType::Eof, .text={}, .line=line_, .column=column_};
    }

    char c = input_[pos_];

    if (c == '(')
    {
        auto tok = make_token(TokenType::LParen, pos_, 1);
        pos_++;
        column_++;
        return tok;
    }

    if (c == ')')
    {
        auto tok = make_token(TokenType::RParen, pos_, 1);
        pos_++;
        column_++;
        return tok;
    }

    if (c == '"')
    {
        return read_string();
    }

    return read_atom();
}

util::Result<void> Tokenizer::skip_list(unsigned depth)
{
    if (depth == 0 || depth > max_import_depth)
        return std::unexpected(util::Error::make<Kind::ParseError>("invalid import nesting depth"));
    const unsigned initial = depth;
    do
    {
        auto token = next();
        if (!token) return std::unexpected(token.error());
        if (token->type == TokenType::LParen)
        {
            if (++depth > max_import_depth)
                return std::unexpected(util::Error::make<Kind::ParseError>("import nesting limit exceeded"));
            auto type = next();
            if (!type) return std::unexpected(type.error());
            if (type->type != TokenType::Atom && type->type != TokenType::String)
                return std::unexpected(util::Error::make<Kind::ParseError>(
                    "expected type name after '('", type->line, type->column));
        }
        else if (token->type == TokenType::Eof)
            return std::unexpected(util::Error::make<Kind::ParseError>(
                "unexpected end of input, missing ')'", token->line, token->column));
        else if (token->type == TokenType::RParen)
            --depth;
    } while (depth >= initial);
    return {};
}

util::Result<std::vector<Token>> Tokenizer::tokenize_all()
{
    std::vector<Token> tokens;
    while (true)
    {
        auto tok = next();
        if (!tok)
            return std::unexpected(tok.error());
        if (tok->type == TokenType::Eof)
            break;
        tokens.push_back(*std::move(tok));
    }
    return tokens;
}

}  // namespace kforge::sexpr
