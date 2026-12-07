#pragma once

#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kforge::util
{
// 调用方负责同一目标文件的串行写入。失败不截断原文件。
inline void replace_file(const std::filesystem::path& path, std::string_view content)
{
    auto temporary = path;
    temporary += ".tmp";
    if (std::filesystem::symlink_status(temporary).type() != std::filesystem::file_type::not_found)
        throw std::filesystem::filesystem_error("Temporary file already exists", temporary,
            std::make_error_code(std::errc::file_exists));
    std::ofstream out;
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(temporary, std::ios::binary | std::ios::trunc);
    try
    {
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
#ifdef _WIN32
        if (!::MoveFileExW(temporary.c_str(), path.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            const auto error = std::error_code(static_cast<int>(::GetLastError()),
                                               std::system_category());
            throw std::filesystem::filesystem_error("cannot replace file", temporary, path, error);
        }
#else
        std::filesystem::rename(temporary, path);
#endif
    }
    catch (...)
    {
        out.exceptions(std::ios::goodbit);
        if (out.is_open()) out.close();
        std::error_code error;
        std::filesystem::remove(temporary, error);
        throw;
    }
}
}
