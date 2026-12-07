#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

#include "core/model/symbol.h"
#include "core/model/types.h"
#include "core/io/sexpr/dom/dom.h"
#include "util/error.h"

namespace kforge::parser {

/// Parses KiCad .kicad_sym symbol library files (v6/v7/v8 format).
class SymbolLibParser {
public:
    static util::Result<core::Library<core::Symbol>> parse(
        const std::filesystem::path& path);

    static util::Result<core::Library<core::Symbol>> parse_buffer(
        std::string_view buffer, const std::string& lib_name = "imported");

    static util::Result<core::Library<core::Symbol>> parse_import(const std::filesystem::path& path);

private:
    static util::Result<core::Library<core::Symbol>> decode(std::string_view buffer, const std::string& lib_name, bool import_only);
    static util::Result<core::Symbol> parse_symbol(const sexpr::DomNode& node,
                                                  std::uint8_t& declared_fields);
    static void parse_property(core::Symbol& sym, const sexpr::DomNode& node,
                                std::uint8_t& declared_fields);
    static void parse_pin(core::Symbol& sym, const sexpr::DomNode& node);
    static util::Result<void> resolve_extends(core::Library<core::Symbol>& lib,
                                               const std::vector<std::uint8_t>& declared_fields);
};

}  // namespace kforge::parser
