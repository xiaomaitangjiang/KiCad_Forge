// 跨平台 UTF-8 路径转换、规范来源键与目录归属判定。
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace kforge::files
{

/// 严格校验 RFC 3629 UTF-8（拒绝非法的续字节、过长编码、UTF-16 代理项及超界码点）。
[[nodiscard]] bool is_valid_utf8(std::string_view text);

/// 按 UTF-8 字节构造路径，避免 Windows 上窄串 std::filesystem::path 按 ANSI 代码页误解码。
[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view utf8);

/// 严格按 UTF-8 校验并构造路径：非法 UTF-8 或内嵌 NUL 返回 nullopt（供恢复日志等持久化路径使用）。
[[nodiscard]] std::optional<std::filesystem::path> try_path_from_utf8(std::string_view utf8);

/// 将 std::filesystem::path 统一编码为 UTF-8 字符串，避免 Windows 窄串 ANSI 转码丢失非 ASCII 字符。
[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path);

/// 规范路径。Windows 上按 ASCII 折叠大小写：逐字节对 UTF-8 调 tolower 会破坏
/// 非 ASCII 字节，这里只折 A-Z，其余字节原样保留。
/// 纯规范化，不判断存在性（可比较尚未创建的路径）。
[[nodiscard]] std::string source_key(const std::filesystem::path& path);

/// 已落盘常规文件的身份键；文件不存在或非常规文件则返回空串。
[[nodiscard]] std::string existing_source_key(const std::filesystem::path& path);

/// 目录归属判断，按路径组件边界比较：
/// C:/libs2 不属于 C:/libs（字符串前缀判断会误判为属于）。
/// 根自身（D:/、/）规范形式以分隔符结尾，前缀命中即跨过组件边界。
/// 既有边界：所有平台均接受 '/' 和 '\' 作为分隔符，首期保留该可观察行为。
[[nodiscard]] bool path_belongs_to(const std::filesystem::path& file,
                                   const std::filesystem::path& root);

}  // namespace kforge::files
