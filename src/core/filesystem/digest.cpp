#include "core/filesystem/digest.h"

#include "core/filesystem/path.h"

#define XXH_INLINE_ALL
#include "third_party/xxhash.h"

#include <array>
#include <cerrno>
#include <cstdio>
#include <sys/stat.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kforge::files
{

namespace detail
{
std::string format_path_for_error(const std::filesystem::path& path);
}

namespace
{

std::string format_digest(XXH64_hash_t hash)
{
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llX", static_cast<unsigned long long>(hash));
    return buffer;
}

}  // namespace

std::string content_digest(std::string_view bytes)
{
    return format_digest(XXH64(bytes.data(), bytes.size(), 0));
}

util::Result<std::string> file_content_digest(const std::filesystem::path& path,
                                              std::uintmax_t expected_size)
{
    auto failed = [&](unsigned long os_code = 0, int posix_code = 0)
    {
        std::string message =
            "Cannot read complete import source: " + detail::format_path_for_error(path);
        if (os_code != 0)
            message += " (Windows error " + std::to_string(os_code) + ")";
        else if (posix_code != 0)
            message += " (error " + std::to_string(posix_code) + ")";
        return std::unexpected(
            util::Error::make<util::Error::Kind::IoError>(std::move(message)));
    };

    // 目录在 POSIX/BSD 上也能被流成功打开：必须基于已打开的句柄确认常规文件，
    // 否则 expected_size == 0 的空读循环会把目录误当成 0 字节文件算出摘要。
#ifdef _WIN32
    std::FILE* file = ::_wfopen(path.c_str(), L"rb");
    if (!file)
    {
        const unsigned long win_err = ::GetLastError();
        const int err_no = errno;
        return failed(win_err, err_no);
    }
#else
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file)
    {
        const int err_no = errno;
        return failed(0, err_no);
    }
#endif

    struct FileCloser
    {
        std::FILE* file;
        ~FileCloser()
        {
            if (file)
                std::fclose(file);
        }
    } closer{file};

#ifdef _WIN32
    struct _stat64 info{};
    const int descriptor = ::_fileno(file);
    if (descriptor < 0 || ::_fstat64(descriptor, &info) != 0)
    {
        const int err_no = errno;
        return failed(0, err_no);
    }
    if ((info.st_mode & _S_IFMT) != _S_IFREG)
        return failed();
#else
    struct stat info{};
    const int descriptor = ::fileno(file);
    if (descriptor < 0 || ::fstat(descriptor, &info) != 0)
    {
        const int err_no = errno;
        return failed(0, err_no);
    }
    if (!S_ISREG(info.st_mode))
        return failed();
#endif

    XXH64_state_t state;
    if (XXH64_reset(&state, 0) != XXH_OK)
        return failed();

    std::array<char, 64 * 1024> block;
    for (;;)
    {
        const std::size_t n = std::fread(block.data(), 1, block.size(), file);
        if (n > expected_size || XXH64_update(&state, block.data(), n) != XXH_OK)
            return failed();
        expected_size -= n;
        if (n < block.size())
        {
            if (std::ferror(file))
            {
                const int err_no = errno;
                return failed(0, err_no);
            }
            break;
        }
    }
    if (expected_size != 0)
        return failed();
    return format_digest(XXH64_digest(&state));
}

}  // namespace kforge::files
