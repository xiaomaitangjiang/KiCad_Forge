#include "core/filesystem/identity.h"

#include "core/filesystem/path.h"

#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/stat.h>
#endif

namespace kforge::files
{

namespace detail
{
std::string format_path_for_error(const std::filesystem::path& path);
}

util::Result<FileIdentity> query_file_identity(const std::filesystem::path& path)
{
    using Kind = util::Error::Kind;
    if (path.empty())
    {
        return std::unexpected(
            util::Error::make<Kind::ValidationError>("Cannot query file identity: path is empty"));
    }

#ifdef _WIN32
    HANDLE handle = ::CreateFileW(path.c_str(), 0,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        const DWORD err = ::GetLastError();
        const std::string utf8_path = detail::format_path_for_error(path);
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
        {
            return std::unexpected(util::Error::make<Kind::NotFound>(
                "File not found: " + utf8_path + " (Windows error " + std::to_string(err) + ")"));
        }
        return std::unexpected(util::Error::make<Kind::IoError>(
            "Cannot query file identity: " + utf8_path + " (Windows error " +
            std::to_string(err) + ")"));
    }

    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = ::GetFileInformationByHandle(handle, &info);
    const DWORD info_err = ok ? 0 : ::GetLastError();
    ::CloseHandle(handle);
    if (!ok)
    {
        return std::unexpected(util::Error::make<Kind::IoError>(
            "Cannot read file information: " + detail::format_path_for_error(path) +
            " (Windows error " + std::to_string(info_err) + ")"));
    }
    return FileIdentity{static_cast<std::uint64_t>(info.dwVolumeSerialNumber),
                        static_cast<std::uint64_t>(info.nFileIndexHigh),
                        static_cast<std::uint64_t>(info.nFileIndexLow)};
#else
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0)
    {
        const int err = errno;
        const std::string utf8_path = detail::format_path_for_error(path);
        if (err == ENOENT || err == ENOTDIR)
        {
            return std::unexpected(util::Error::make<Kind::NotFound>(
                "File not found: " + utf8_path + " (errno " + std::to_string(err) + ")"));
        }
        return std::unexpected(util::Error::make<Kind::IoError>(
            "Cannot query file identity: " + utf8_path + " (errno " + std::to_string(err) + ")"));
    }
    return FileIdentity{static_cast<std::uint64_t>(st.st_dev), 0,
                        static_cast<std::uint64_t>(st.st_ino)};
#endif
}

}  // namespace kforge::files
