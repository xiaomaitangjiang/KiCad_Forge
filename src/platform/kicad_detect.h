// Cross-platform KiCad installation detector — CRTP pattern.
// Windows: registry search  |  macOS: /Applications search  |  Linux: known paths
#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace kforge::platform
{

namespace detail
{

/// 单条候选 KiCad 安装记录（来自注册表卸载项或标准目录回退）；
/// 字段统一存宽字符，避免 Windows ANSI 代码页丢失中文路径。
struct InstallRecord
{
    std::wstring display_name;
    std::wstring display_version;
    std::wstring publisher;
    std::wstring install_location;
    std::wstring uninstall_string;
    std::wstring display_icon;
    bool from_hkcu = false;
    bool from_registry = true;
};

/// 判断 share/kicad 下是否至少存在一个标准库子目录，用于区分真实安装与卸载残留空目录。
inline bool has_library_subdirs(const std::filesystem::path& share_dir)
{
    for (const char* sub : {"symbols", "footprints", "3dmodels"})
    {
        std::error_code ec;
        if (std::filesystem::is_directory(share_dir / sub, ec) && !ec)
            return true;
    }
    return false;
}

/// 规范化并转换为 '/' 分隔的 UTF-8 路径，去掉末尾 '/'（保留 '/' 与盘符根如 'C:/'）。
inline std::string path_to_utf8_generic(const std::filesystem::path& path)
{
    const auto u8 = path.lexically_normal().generic_u8string();
    std::string out(reinterpret_cast<const char*>(u8.data()), u8.size());
    while (out.size() > 1 && out.back() == '/')
    {
        if (out.size() == 3 && out[1] == ':')
            break;
        out.pop_back();
    }
    return out;
}

/// 仅折叠 ASCII A-Z 为小写（不依赖全局 locale，避免破坏宽字符比较）。
inline std::wstring to_lower_ascii(std::wstring_view s)
{
    std::wstring out(s);
    for (wchar_t& ch : out)
    {
        if (ch >= L'A' && ch <= L'Z')
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return out;
}

/// 裁剪首尾空白字符（空格、制表符、换行）。
inline std::wstring_view trim_ws(std::wstring_view s)
{
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n'))
        s.remove_suffix(1);
    return s;
}

/// 去除路径首尾空白、成对双引号和多余尾分隔符（保留 '/' 与盘符根如 'C:\'）。
inline std::wstring unquote_path(std::wstring_view raw)
{
    auto s = trim_ws(raw);
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"')
    {
        s.remove_prefix(1);
        s.remove_suffix(1);
        s = trim_ws(s);
    }
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/'))
    {
        if (s.size() == 3 && s[1] == L':')
            break;
        s.remove_suffix(1);
    }
    return std::wstring(s);
}

/// 过滤注册表卸载项：仅匹配 KiCad 本体（如 "KiCad"、"KiCad 10.0"、"KiCad (64-bit)" 或 Publisher=="KiCad"），
/// 排除 "KiCad Forge" 等名称以 "KiCad " 开头的第三方应用，防止扫描 HKCU 时误匹配自身。
inline bool is_kicad_entry(std::wstring_view display_name, std::wstring_view publisher)
{
    const std::wstring name = to_lower_ascii(trim_ws(display_name));
    const std::wstring pub = to_lower_ascii(trim_ws(publisher));
    if (name == L"kicad")
        return true;
    if (name.starts_with(L"kicad "))
    {
        const auto rest = trim_ws(std::wstring_view(name).substr(6));
        if (!rest.empty() && ((rest[0] >= L'0' && rest[0] <= L'9') || rest[0] == L'('))
            return true;
        if (pub == L"kicad")
            return true;
    }
    return false;
}

/// 从版本串或标题中提取最多 4 段十进制版本号，用于替代容易出错的字符串字典序比较（如 "9.0" > "10.0"）。
inline std::vector<int> parse_version(std::wstring_view text)
{
    std::size_t i = 0;
    while (i < text.size() && (text[i] < L'0' || text[i] > L'9'))
        ++i;
    if (i >= text.size())
        return {};

    std::vector<int> parts;
    while (i < text.size() && parts.size() < 4)
    {
        if (text[i] < L'0' || text[i] > L'9')
            break;
        int val = 0;
        while (i < text.size() && text[i] >= L'0' && text[i] <= L'9')
        {
            if (val <= 1000000)
                val = val * 10 + (text[i] - L'0');
            ++i;
        }
        parts.push_back(val);
        if (i + 1 < text.size() && text[i] == L'.' && text[i + 1] >= L'0' && text[i + 1] <= L'9')
            ++i;
        else
            break;
    }
    return parts;
}

/// 按数值逐段比较版本号（缺失的尾段按 0 补齐），返回 -1 / 0 / 1。
inline int compare_versions(const std::vector<int>& a, const std::vector<int>& b)
{
    const std::size_t n = std::max(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i)
    {
        const int va = i < a.size() ? a[i] : 0;
        const int vb = i < b.size() ? b[i] : 0;
        if (va != vb)
            return va < vb ? -1 : 1;
    }
    return 0;
}

/// 从 UninstallString 命令行中提取可执行文件路径（兼容带引号带参数与无引号带空格路径）。
inline std::wstring parse_command_exe(std::wstring_view raw)
{
    auto s = trim_ws(raw);
    if (s.empty())
        return {};
    if (s.front() == L'"')
    {
        const std::size_t close = s.find(L'"', 1);
        if (close != std::wstring_view::npos)
            return std::wstring(trim_ws(s.substr(1, close - 1)));
        s.remove_prefix(1);
        s = trim_ws(s);
    }
    const std::wstring lower = to_lower_ascii(s);
    std::size_t pos = 0;
    while ((pos = lower.find(L".exe", pos)) != std::wstring::npos)
    {
        const std::size_t end = pos + 4;
        if (end == lower.size() || lower[end] == L' ' || lower[end] == L'\t')
            return std::wstring(trim_ws(s.substr(0, end)));
        pos = end;
    }
    const std::size_t ws = s.find_first_of(L" \t");
    return std::wstring(ws == std::wstring_view::npos ? s : trim_ws(s.substr(0, ws)));
}

/// 从 DisplayIcon 中提取图标文件路径并剥离末尾的 ",<图标索引>"（如 ",0" 或 ",-1"）。
inline std::wstring parse_icon_path(std::wstring_view raw)
{
    auto s = trim_ws(raw);
    if (s.empty())
        return {};
    if (s.front() == L'"')
    {
        const std::size_t close = s.find(L'"', 1);
        if (close != std::wstring_view::npos)
            return std::wstring(trim_ws(s.substr(1, close - 1)));
        s.remove_prefix(1);
        s = trim_ws(s);
    }
    const std::size_t comma = s.rfind(L',');
    if (comma != std::wstring_view::npos)
    {
        const auto suffix = trim_ws(s.substr(comma + 1));
        if (!suffix.empty())
        {
            std::size_t j = (suffix.front() == L'-') ? 1 : 0;
            if (j < suffix.size())
            {
                bool digits_only = true;
                for (; j < suffix.size(); ++j)
                {
                    if (suffix[j] < L'0' || suffix[j] > L'9')
                    {
                        digits_only = false;
                        break;
                    }
                }
                if (digits_only)
                    s = trim_ws(s.substr(0, comma));
            }
        }
    }
    return std::wstring(s);
}

/// 从候选根目录定位真实存在的 share/kicad 目录；兼容 bin/ 目录（如来自 DisplayIcon/PATH）及直接传入 share/kicad。
inline std::optional<std::filesystem::path> resolve_share_dir(const std::filesystem::path& root)
{
    if (root.empty())
        return std::nullopt;
    std::error_code ec;
    const auto direct = root / L"share" / L"kicad";
    if (std::filesystem::is_directory(direct, ec) && !ec)
        return direct;

    const std::wstring leaf = to_lower_ascii(root.filename().wstring());
    if (leaf == L"bin" && root.has_parent_path())
    {
        ec.clear();
        const auto parent_share = root.parent_path() / L"share" / L"kicad";
        if (std::filesystem::is_directory(parent_share, ec) && !ec)
            return parent_share;
    }

    if (leaf == L"kicad" && to_lower_ascii(root.parent_path().filename().wstring()) == L"share")
    {
        ec.clear();
        if (std::filesystem::is_directory(root, ec) && !ec)
            return root;
    }
    return std::nullopt;
}

/// 从候选记录中先过滤与验证目录存在，再按优先级择优返回 UTF-8 路径：
/// 1. 含库子目录 > 空 share/kicad；2. 数字版本号更高；3. 注册表来源 > 目录回退；4. HKCU > HKLM；5. 路径确定性平局。
inline std::string select_share_path(const std::vector<InstallRecord>& records)
{
    struct Candidate
    {
        bool has_library_subdirs = false;
        std::vector<int> version;
        bool from_registry = false;
        bool from_hkcu = false;
        std::string utf8_share_path;
    };

    std::vector<Candidate> candidates;
    for (const auto& rec : records)
    {
        if (rec.from_registry && !is_kicad_entry(rec.display_name, rec.publisher))
            continue;

        // 按 InstallLocation -> UninstallString -> DisplayIcon 顺序提取候选根并验证，
        // 避免某一字段残留或缺失时直接放弃其余有效路径。
        std::vector<std::filesystem::path> roots;
        if (const auto loc = unquote_path(rec.install_location); !loc.empty())
            roots.emplace_back(loc);
        if (const auto exe = parse_command_exe(rec.uninstall_string); !exe.empty())
        {
            if (const auto parent = std::filesystem::path(exe).parent_path(); !parent.empty())
                roots.push_back(parent);
        }
        if (const auto icon = parse_icon_path(rec.display_icon); !icon.empty())
        {
            if (const auto parent = std::filesystem::path(icon).parent_path(); !parent.empty())
                roots.push_back(parent);
        }

        std::optional<std::filesystem::path> share;
        std::filesystem::path matched_root;
        for (const auto& root : roots)
        {
            if (auto resolved = resolve_share_dir(root))
            {
                share = std::move(resolved);
                matched_root = root;
                break;
            }
        }
        if (!share)
            continue;

        std::vector<int> version = parse_version(rec.display_version);
        if (version.empty())
            version = parse_version(rec.display_name);
        if (version.empty())
        {
            version = parse_version(matched_root.filename().wstring());
            if (version.empty() && to_lower_ascii(matched_root.filename().wstring()) == L"bin")
                version = parse_version(matched_root.parent_path().filename().wstring());
        }

        candidates.push_back(Candidate{
            .has_library_subdirs = has_library_subdirs(*share),
            .version = std::move(version),
            .from_registry = rec.from_registry,
            .from_hkcu = rec.from_hkcu,
            .utf8_share_path = path_to_utf8_generic(*share),
        });
    }

    if (candidates.empty())
        return "";

    const auto best = std::max_element(
        candidates.begin(), candidates.end(),
        [](const Candidate& lhs, const Candidate& rhs)
        {
            if (lhs.has_library_subdirs != rhs.has_library_subdirs)
                return !lhs.has_library_subdirs && rhs.has_library_subdirs;
            if (const int cmp = compare_versions(lhs.version, rhs.version); cmp != 0)
                return cmp < 0;
            if (lhs.from_registry != rhs.from_registry)
                return !lhs.from_registry && rhs.from_registry;
            if (lhs.from_hkcu != rhs.from_hkcu)
                return !lhs.from_hkcu && rhs.from_hkcu;
            return lhs.utf8_share_path < rhs.utf8_share_path;
        });

    return best->utf8_share_path;
}

/// 注册表未找到有效安装时，扫描标准安装根目录及其一级版本子目录（如 9.0、10.0）。
inline std::vector<InstallRecord> scan_install_roots(
    const std::vector<std::filesystem::path>& roots)
{
    std::vector<InstallRecord> out;
    for (const auto& root : roots)
    {
        if (root.empty())
            continue;
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec) || ec)
            continue;

        out.push_back(InstallRecord{
            .install_location = root.wstring(),
            .from_hkcu = false,
            .from_registry = false,
        });

        ec.clear();
        for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code entry_ec;
            if (!it->is_directory(entry_ec) || entry_ec)
                continue;
            const auto child = it->path();
            out.push_back(InstallRecord{
                .display_version = child.filename().wstring(),
                .install_location = child.wstring(),
                .from_hkcu = false,
                .from_registry = false,
            });
        }
    }
    return out;
}

#ifdef _WIN32

/// 宽字符读取注册表 REG_SZ / REG_EXPAND_SZ 值；两阶段查询长度以兼容末尾未补 '\0' 的数据，并展开环境变量。
inline std::wstring read_reg_wstring(HKEY key, const wchar_t* value_name)
{
    DWORD type = 0;
    DWORD bytes = 0;
    LSTATUS rc = RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t))
        return {};

    std::wstring buf(bytes / sizeof(wchar_t) + 1, L'\0');
    DWORD actual_bytes = bytes;
    rc = RegQueryValueExW(key, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &actual_bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ))
        return {};

    std::size_t char_len = actual_bytes / sizeof(wchar_t);
    if (char_len > buf.size())
        char_len = buf.size();
    buf.resize(char_len);
    const std::size_t nul = buf.find(L'\0');
    if (nul != std::wstring::npos)
        buf.resize(nul);

    if (type == REG_EXPAND_SZ && !buf.empty())
    {
        const DWORD needed = ExpandEnvironmentStringsW(buf.c_str(), nullptr, 0);
        if (needed > 1)
        {
            std::wstring expanded(needed, L'\0');
            const DWORD written = ExpandEnvironmentStringsW(buf.c_str(), expanded.data(), needed);
            if (written > 0 && written <= needed)
            {
                expanded.resize(written);
                const std::size_t exp_nul = expanded.find(L'\0');
                if (exp_nul != std::wstring::npos)
                    expanded.resize(exp_nul);
                return expanded;
            }
        }
    }
    return buf;
}

/// 枚举指定注册表蜂巢与 64/32 位视图下的卸载子键，仅收集命中 is_kicad_entry 的记录。
inline void enum_uninstall_records(HKEY hive, const wchar_t* subkey_path, REGSAM view_flags,
                                   bool from_hkcu, std::vector<InstallRecord>& out)
{
    HKEY hk = nullptr;
    if (RegOpenKeyExW(hive, subkey_path, 0, KEY_READ | view_flags, &hk) != ERROR_SUCCESS)
        return;

    DWORD idx = 0;
    for (;;)
    {
        wchar_t subkey[256];
        DWORD subkey_len = 256;
        const LSTATUS rc = RegEnumKeyExW(hk, idx++, subkey, &subkey_len, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS)
            break;
        if (rc == ERROR_MORE_DATA)
            continue;
        if (rc != ERROR_SUCCESS)
            break;

        HKEY sk = nullptr;
        if (RegOpenKeyExW(hk, subkey, 0, KEY_READ | view_flags, &sk) != ERROR_SUCCESS)
            continue;

        const std::wstring display_name = read_reg_wstring(sk, L"DisplayName");
        const std::wstring publisher = read_reg_wstring(sk, L"Publisher");
        if (is_kicad_entry(display_name, publisher))
        {
            out.push_back(InstallRecord{
                .display_name = display_name,
                .display_version = read_reg_wstring(sk, L"DisplayVersion"),
                .publisher = publisher,
                .install_location = read_reg_wstring(sk, L"InstallLocation"),
                .uninstall_string = read_reg_wstring(sk, L"UninstallString"),
                .display_icon = read_reg_wstring(sk, L"DisplayIcon"),
                .from_hkcu = from_hkcu,
                .from_registry = true,
            });
        }
        RegCloseKey(sk);
    }
    RegCloseKey(hk);
}

#endif  // _WIN32

}  // namespace detail

// CRTP base
template <typename Derived>
class KicadDetectorBase
{
public:
    /// Returns the share/kicad directory path, or empty string if not found.
    static std::string find_share_path()
    {
        return Derived::find_share_path_impl();
    }
};

// ============================================================
// macOS / Linux — search known paths
// ============================================================
#if defined(__APPLE__) || defined(__linux__)

class UnixKicadDetector : public KicadDetectorBase<UnixKicadDetector>
{
public:
    static std::string find_share_path_impl()
    {
        const char* candidates[] = {
#ifdef __APPLE__
            "/Applications/KiCad/KiCad.app/Contents/SharedSupport",
            "/Library/Application Support/kicad",
#else
            "/usr/share/kicad",
            "/usr/local/share/kicad",
            "/opt/kicad/share/kicad",
#endif
        };
        // 优先返回包含实际库子目录的路径，其次退回首个存在的候选目录。
        std::string first_existing;
        for (const char* p : candidates)
        {
            std::error_code ec;
            if (!std::filesystem::is_directory(p, ec) || ec)
                continue;
            if (detail::has_library_subdirs(p))
                return p;
            if (first_existing.empty())
                first_existing = p;
        }
        return first_existing;
    }
};

using NativeKicadDetector = UnixKicadDetector;

#endif  // __APPLE__ || __linux__

// ============================================================
// Windows — registry search
// ============================================================
#ifdef _WIN32

class WinKicadDetector : public KicadDetectorBase<WinKicadDetector>
{
public:
    static std::string find_share_path_impl()
    {
        constexpr const wchar_t* kUninstallSubkey =
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";

        // 覆盖系统级（HKLM）与当前用户级（HKCU）的 64 位和 32 位卸载视图。
        std::vector<detail::InstallRecord> records;
        detail::enum_uninstall_records(HKEY_LOCAL_MACHINE, kUninstallSubkey, KEY_WOW64_64KEY, false, records);
        detail::enum_uninstall_records(HKEY_LOCAL_MACHINE, kUninstallSubkey, KEY_WOW64_32KEY, false, records);
        detail::enum_uninstall_records(HKEY_CURRENT_USER, kUninstallSubkey, KEY_WOW64_64KEY, true, records);
        detail::enum_uninstall_records(HKEY_CURRENT_USER, kUninstallSubkey, KEY_WOW64_32KEY, true, records);

        if (auto found = detail::select_share_path(records); !found.empty())
            return found;

        // 注册表均未命中有效目录时，回退扫描标准安装目录及 PATH 中的 KiCad 可执行文件。
        std::vector<std::filesystem::path> std_roots;
        if (const wchar_t* local_app_data = _wgetenv(L"LOCALAPPDATA"); local_app_data && *local_app_data)
            std_roots.push_back(std::filesystem::path(local_app_data) / L"Programs" / L"KiCad");
        if (const wchar_t* pf = _wgetenv(L"ProgramFiles"); pf && *pf)
            std_roots.push_back(std::filesystem::path(pf) / L"KiCad");
        if (const wchar_t* pf86 = _wgetenv(L"ProgramFiles(x86)"); pf86 && *pf86)
            std_roots.push_back(std::filesystem::path(pf86) / L"KiCad");

        auto fallback = detail::scan_install_roots(std_roots);
        for (const wchar_t* exe : {L"kicad-cli.exe", L"kicad.exe"})
        {
            std::vector<wchar_t> buf(32768, L'\0');
            const DWORD len = SearchPathW(nullptr, exe, nullptr, static_cast<DWORD>(buf.size()), buf.data(), nullptr);
            if (len > 0 && len < buf.size())
            {
                if (const auto parent = std::filesystem::path(buf.data()).parent_path(); !parent.empty())
                {
                    fallback.push_back(detail::InstallRecord{
                        .install_location = parent.wstring(),
                        .from_hkcu = false,
                        .from_registry = false,
                    });
                }
            }
        }
        return detail::select_share_path(fallback);
    }
};

using NativeKicadDetector = WinKicadDetector;

#endif  // _WIN32

}  // namespace kforge::platform
