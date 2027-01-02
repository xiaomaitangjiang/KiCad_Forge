#include "core/filesystem/path.h"

#include <cstddef>
#include <cstdint>
#include <system_error>

namespace kforge::files
{

bool is_valid_utf8(std::string_view text)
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
            if (i + 1 >= text.size())
                return false;
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            if ((b1 & 0xC0) != 0x80)
                return false;
            i += 2;
            continue;
        }
        if (b0 >= 0xE0 && b0 <= 0xEF)
        {
            if (i + 2 >= text.size())
                return false;
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80)
                return false;
            if (b0 == 0xE0 && b1 < 0xA0)
                return false;  // overlong
            if (b0 == 0xED && b1 >= 0xA0)
                return false;  // UTF-16 surrogate
            i += 3;
            continue;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4)
        {
            if (i + 3 >= text.size())
                return false;
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(text[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80)
                return false;
            if (b0 == 0xF0 && b1 < 0x90)
                return false;  // overlong
            if (b0 == 0xF4 && b1 > 0x8F)
                return false;  // > U+10FFFF
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

std::filesystem::path path_from_utf8(std::string_view utf8)
{
    if (utf8.empty())
        return {};
    const auto* bytes = reinterpret_cast<const char8_t*>(utf8.data());
    return std::filesystem::path(std::u8string_view(bytes, utf8.size()));
}

std::optional<std::filesystem::path> try_path_from_utf8(std::string_view utf8)
{
    if (utf8.find('\0') != std::string_view::npos || !is_valid_utf8(utf8))
        return std::nullopt;
    return path_from_utf8(utf8);
}

std::string path_to_utf8(const std::filesystem::path& path)
{
    if (path.empty())
        return {};
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::string source_key(const std::filesystem::path& path)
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

std::string existing_source_key(const std::filesystem::path& path)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error)
        return {};
    return source_key(path);
}

bool path_belongs_to(const std::filesystem::path& file, const std::filesystem::path& root)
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

namespace detail
{

namespace
{

constexpr char kHexDigits[] = "0123456789ABCDEF";

#ifdef _WIN32
void append_utf8_codepoint(std::string& out, std::uint32_t cp)
{
    if (cp <= 0x7Fu)
    {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp <= 0x7FFu)
    {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp <= 0xFFFFu)
    {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void append_escaped_utf16_unit(std::string& out, std::uint16_t unit)
{
    out.push_back('\\');
    out.push_back('u');
    out.push_back(kHexDigits[(unit >> 12) & 0xFu]);
    out.push_back(kHexDigits[(unit >> 8) & 0xFu]);
    out.push_back(kHexDigits[(unit >> 4) & 0xFu]);
    out.push_back(kHexDigits[unit & 0xFu]);
}
#else
void append_escaped_byte(std::string& out, unsigned char byte)
{
    out.push_back('\\');
    out.push_back('x');
    out.push_back(kHexDigits[(byte >> 4) & 0xFu]);
    out.push_back(kHexDigits[byte & 0xFu]);
}
#endif

}  // namespace

/// 仅用于错误文本的永不抛异常路径格式化：
/// - 合法原生路径输出与 path_to_utf8 完全一致的标准 UTF-8；
/// - Windows 孤立 UTF-16 代理项转义为 \uXXXX，POSIX 非法字节转义为 \xNN，
///   确保结果恒为合法 RFC 3629 UTF-8 且可经 nlohmann::json 序列化。
std::string format_path_for_error(const std::filesystem::path& path)
{
    if (path.empty())
        return {};
#ifdef _WIN32
    const std::wstring_view native = path.native();
    std::string out;
    out.reserve(native.size());
    for (std::size_t i = 0; i < native.size(); ++i)
    {
        const std::uint16_t u = static_cast<std::uint16_t>(native[i]);
        if (u >= 0xD800u && u <= 0xDBFFu)
        {
            if (i + 1 < native.size())
            {
                const std::uint16_t lo = static_cast<std::uint16_t>(native[i + 1]);
                if (lo >= 0xDC00u && lo <= 0xDFFFu)
                {
                    const std::uint32_t cp =
                        0x10000u +
                        ((static_cast<std::uint32_t>(u - 0xD800u) << 10) |
                         static_cast<std::uint32_t>(lo - 0xDC00u));
                    append_utf8_codepoint(out, cp);
                    ++i;
                    continue;
                }
            }
            append_escaped_utf16_unit(out, u);
        }
        else if (u >= 0xDC00u && u <= 0xDFFFu)
        {
            append_escaped_utf16_unit(out, u);
        }
        else
        {
            append_utf8_codepoint(out, u);
        }
    }
    return out;
#else
    const std::string_view native = path.native();
    std::string out;
    out.reserve(native.size());
    std::size_t i = 0;
    while (i < native.size())
    {
        const unsigned char b0 = static_cast<unsigned char>(native[i]);
        if (b0 <= 0x7Fu)
        {
            out.push_back(native[i]);
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu && i + 1 < native.size())
        {
            const unsigned char b1 = static_cast<unsigned char>(native[i + 1]);
            if ((b1 & 0xC0u) == 0x80u)
            {
                out.append(native.data() + i, 2);
                i += 2;
                continue;
            }
        }
        else if (b0 >= 0xE0u && b0 <= 0xEFu && i + 2 < native.size())
        {
            const unsigned char b1 = static_cast<unsigned char>(native[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(native[i + 2]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u &&
                !(b0 == 0xE0u && b1 < 0xA0u) && !(b0 == 0xEDu && b1 >= 0xA0u))
            {
                out.append(native.data() + i, 3);
                i += 3;
                continue;
            }
        }
        else if (b0 >= 0xF0u && b0 <= 0xF4u && i + 3 < native.size())
        {
            const unsigned char b1 = static_cast<unsigned char>(native[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(native[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(native[i + 3]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u &&
                !(b0 == 0xF0u && b1 < 0x90u) && !(b0 == 0xF4u && b1 > 0x8Fu))
            {
                out.append(native.data() + i, 4);
                i += 4;
                continue;
            }
        }
        append_escaped_byte(out, b0);
        ++i;
    }
    return out;
#endif
}

}  // namespace detail

}  // namespace kforge::files
