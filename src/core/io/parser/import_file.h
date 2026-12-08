#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#include "util/error.h"

namespace kforge::parser {

inline util::Result<std::string> read_import_file(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size >= 0 && static_cast<std::uintmax_t>(size) <= std::string{}.max_size()
        && size <= std::numeric_limits<std::streamsize>::max())
    {
        std::string bytes(static_cast<std::size_t>(size), '\0');
        file.seekg(0);
        if (file.read(bytes.data(), static_cast<std::streamsize>(size))
            && file.peek() == std::ifstream::traits_type::eof() && !file.bad())
            return bytes;
    }
    const auto name = path.u8string();
    return std::unexpected(util::Error::make<util::Error::Kind::IoError>(
        "Cannot read file: " + std::string(name.begin(), name.end())));
}

}  // namespace kforge::parser
