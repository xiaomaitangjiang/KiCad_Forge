// 物理文件身份标识与查询接口（Windows 句柄信息 / POSIX stat）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>

#include "util/error.h"

namespace kforge::files
{

/// 文件的物理身份标识（Windows: volume serial + file index；POSIX: st_dev + st_ino）。
struct FileIdentity
{
    std::uint64_t device = 0;
    std::uint64_t inode_hi = 0;
    std::uint64_t inode_lo = 0;

    bool operator==(const FileIdentity&) const = default;
};

struct FileIdentityHash
{
    std::size_t operator()(const FileIdentity& id) const noexcept
    {
        std::size_t h = std::hash<std::uint64_t>{}(id.device);
        h ^= std::hash<std::uint64_t>{}(id.inode_hi) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<std::uint64_t>{}(id.inode_lo) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

/// 查询路径对应文件的物理身份。
/// 错误分类顺序：
///   1. 空路径（系统调用前）-> ValidationError
///   2. 路径或父路径不存在（POSIX ENOENT/ENOTDIR；Windows ERROR_FILE_NOT_FOUND/ERROR_PATH_NOT_FOUND）-> NotFound
///   3. 其余系统查询失败（含拒绝访问、共享冲突）-> IoError（含 UTF-8 路径与原始数字错误码）
[[nodiscard]] util::Result<FileIdentity> query_file_identity(const std::filesystem::path& path);

}  // namespace kforge::files
