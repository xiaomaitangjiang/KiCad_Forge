#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <source_location>
#include <string_view>

namespace kforge::util
{
void install_crash_handlers();
#ifndef _WIN32
void install_thread_altstack() noexcept;
#endif
void set_crash_log_path(const std::filesystem::path& path);
std::string capture_stacktrace(std::size_t skip = 1);
void report_current_exception(bool to_stderr = false) noexcept;
void log_error_trace(std::string_view message,
                     std::source_location location = std::source_location::current());
}
