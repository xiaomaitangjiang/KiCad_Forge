#pragma once

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace kforge::core
{

inline std::string normalize_material_field(std::string_view value)
{
    const auto space = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!value.empty() && space(value.front())) value.remove_prefix(1);
    while (!value.empty() && space(value.back())) value.remove_suffix(1);
    std::string normalized(value);
    for (auto& ch : normalized)
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return normalized;
}

inline std::optional<std::string> normalize_lcsc_id(std::string_view value)
{
    const auto digit = [](unsigned char c) { return c >= '0' && c <= '9'; };
    auto text = normalize_material_field(value);
    if (!text.empty() && std::all_of(text.begin(), text.end(), digit))
        text.insert(text.begin(), 'C');
    if (text.size() < 2 || text.front() != 'C' ||
        !std::all_of(text.begin() + 1, text.end(), digit))
        return std::nullopt;
    return text;
}

}  // namespace kforge::core
