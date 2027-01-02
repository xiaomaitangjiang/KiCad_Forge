// 文件与内存字节内容摘要（XXH64 十六进制，与恢复日志和 KF ID 格式兼容）。
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "util/error.h"

namespace kforge::files
{

/// 计算内存字节内容的 XXH64 十六进制摘要（16 位大写十六进制）。
[[nodiscard]] std::string content_digest(std::string_view bytes);

/// 流式文件内容摘要（64KB 块读，与 content_digest/恢复日志格式完全等价；
/// 基于已打开句柄确认为常规文件，且整段读取成功、实际字节数严格等于 expected_size 才返回摘要）。
[[nodiscard]] util::Result<std::string> file_content_digest(const std::filesystem::path& path,
                                                            std::uintmax_t expected_size);

}  // namespace kforge::files
