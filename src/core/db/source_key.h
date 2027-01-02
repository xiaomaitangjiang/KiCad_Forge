// 已落盘来源的身份标识：规范绝对路径。
// 库名、封装名只是显示字段，跨目录同名（Device.kicad_sym / 自建 Device.kicad_sym）
// 必须落在不同行上，靠这个键区分；未落盘的虚拟记录保持空串，由 UUID 识别。
#pragma once

#include "core/filesystem/path.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace kforge::storage
{

using files::existing_source_key;
using files::is_valid_utf8;
using files::path_belongs_to;
using files::path_from_utf8;
using files::path_to_utf8;
using files::source_key;
using files::try_path_from_utf8;

/// 判定路径是否位于官方 KiCad 目录（<任意>/share/kicad/...）：
/// 先走 weakly_canonical，若路径尚未挂载或失败则退回 lexically_normal()，再按连续路径组件 share + kicad 匹配。
inline bool is_official_kicad_path(const std::filesystem::path& path)
{
    if (path.empty())
        return false;
    std::string norm = source_key(path);
    if (norm.empty())
    {
        const auto u8 = path.lexically_normal().generic_u8string();
        norm.assign(reinterpret_cast<const char*>(u8.data()), u8.size());
#ifdef _WIN32
        for (char& c : norm)
        {
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        }
#endif
    }
    bool prev_share = false;
    for (const auto& component : path_from_utf8(norm))
    {
        const auto u8 = component.generic_u8string();
        const std::string comp(reinterpret_cast<const char*>(u8.data()), u8.size());
        if (prev_share && comp == "kicad")
            return true;
        prev_share = (comp == "share");
    }
    return false;
}

/// is_official_kicad_path 的 UTF-8 字符串便捷入口。
inline bool is_official_kicad_utf8(std::string_view utf8_path)
{
    return !utf8_path.empty() && is_official_kicad_path(path_from_utf8(utf8_path));
}

/// 封装引用里的 .pretty 库名："Pkg:Name" → "Pkg"，无前缀返回空串
inline std::string footprint_lib_name_of(const std::string& reference)
{
    auto colon = reference.find(':');
    if (colon == std::string::npos)
        return {};
    return reference.substr(0, colon);
}

}  // namespace kforge::storage
