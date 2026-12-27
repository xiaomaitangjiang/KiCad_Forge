// 已落盘来源的身份标识：规范绝对路径。
// 库名、封装名只是显示字段，跨目录同名（Device.kicad_sym / 自建 Device.kicad_sym）
// 必须落在不同行上，靠这个键区分；未落盘的虚拟记录保持空串，由 UUID 识别。
#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace kforge::storage
{

/// 严格校验 RFC 3629 UTF-8（拒绝非法的续字节、过长编码、UTF-16 代理项及超界码点）。
inline bool is_valid_utf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size())
    {
        const unsigned char b0 = static_cast<unsigned char>(text[i]);
        if (b0 <= 0x7F)
        {
            ++i;
            continue;
        }
        if (b0 >= 0xC2 && b0 <= 0xDF)
        {
            if (i + 1 >= text.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            if ((b1 & 0xC0) != 0x80) return false;
            i += 2;
            continue;
        }
        if (b0 >= 0xE0 && b0 <= 0xEF)
        {
            if (i + 2 >= text.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false;  // overlong
            if (b0 == 0xED && b1 >= 0xA0) return false;  // UTF-16 surrogate
            i += 3;
            continue;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4)
        {
            if (i + 3 >= text.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(text[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false;  // overlong
            if (b0 == 0xF4 && b1 > 0x8F) return false;  // > U+10FFFF
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

/// 按 UTF-8 字节构造路径，避免 Windows 上窄串 std::filesystem::path 按 ANSI 代码页误解码。
inline std::filesystem::path path_from_utf8(std::string_view utf8)
{
    if (utf8.empty())
        return {};
    const auto* bytes = reinterpret_cast<const char8_t*>(utf8.data());
    return std::filesystem::path(std::u8string_view(bytes, utf8.size()));
}

/// 严格按 UTF-8 校验并构造路径：非法 UTF-8 或内嵌 NUL 返回 nullopt（供恢复日志等持久化路径使用）。
inline std::optional<std::filesystem::path> try_path_from_utf8(std::string_view utf8)
{
    if (utf8.find('\0') != std::string_view::npos || !is_valid_utf8(utf8))
        return std::nullopt;
    return path_from_utf8(utf8);
}

/// 将 std::filesystem::path 统一编码为 UTF-8 字符串，避免 Windows 窄串 ANSI 转码丢失非 ASCII 字符。
inline std::string path_to_utf8(const std::filesystem::path& path)
{
    if (path.empty())
        return {};
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

/// 规范路径。Windows 上按 ASCII 折叠大小写：逐字节对 UTF-8 调 tolower 会破坏
/// 非 ASCII 字节，这里只折 A-Z，其余字节原样保留。
/// 纯规范化，不判断存在性（可比较尚未创建的路径）。
inline std::string source_key(const std::filesystem::path& path)
{
    if (path.empty())
        return {};
    std::error_code error;
    auto canonical = std::filesystem::weakly_canonical(path, error);
    if (error)
    {
        // Windows 上并发 ReplaceFileW 时对叶文件调 weakly_canonical 可能短暂返回共享冲突；
        // 回退到规范化父目录 + 文件名，确保并发读/写计算出完全一致的来源锁键。
        const auto parent = path.parent_path();
        const auto leaf = path.filename();
        std::error_code parent_ec;
        if (!leaf.empty() && !parent.empty())
        {
            auto canon_parent = std::filesystem::weakly_canonical(parent, parent_ec);
            if (!parent_ec)
            {
                canonical = canon_parent / leaf;
                error.clear();
            }
        }
        if (error)
            return {};
    }
    const auto u8 = canonical.generic_u8string();
    std::string text(reinterpret_cast<const char*>(u8.data()), u8.size());
#ifdef _WIN32
    for (char& c : text)
    {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
#endif
    return text;
}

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

/// 已落盘来源的身份键；文件不存在则返回空串 —— 未落盘的虚拟记录保持 NULL，
/// 由 UUID 识别。
inline std::string existing_source_key(const std::filesystem::path& path)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error)
        return {};
    return source_key(path);
}

/// 目录归属判断，按路径组件边界比较：
/// C:/libs2 不属于 C:/libs（字符串前缀判断会误判为属于）。
/// 根自身（D:/、/）不能被裁成 D: —— 它的规范形式本来就以分隔符结尾，
/// 前缀命中的那一刻边界已经成立，不能再要求一个跟在后面的分隔符。
inline bool path_belongs_to(const std::filesystem::path& file,
                            const std::filesystem::path& root)
{
    if (root.empty() || file.empty())
        return false;
    auto base = source_key(root);
    auto child = source_key(file);
    if (base.empty() || child.empty())
        return false;
    if (child.size() < base.size())
        return false;
    if (child.compare(0, base.size(), base) != 0)
        return false;
    if (child.size() == base.size())
        return true;
    if (child[base.size()] == '/' || child[base.size()] == '\\')
        return true;
    // 根自带尾分隔符（D:/、/）：前缀命中即已跨过组件边界
    return base.back() == '/' || base.back() == '\\';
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
