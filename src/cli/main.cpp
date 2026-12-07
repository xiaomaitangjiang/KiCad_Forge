#include "cli.h"
#include "version.h"
#include "util/stacktrace.h"
#include <cpptrace/from_current.hpp>

#include <iostream>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace
{
std::vector<std::string> arguments(int argc, char** argv)
{
#ifdef _WIN32
    struct WideArguments
    {
        wchar_t** values;
        ~WideArguments() { LocalFree(values); }
    };
    WideArguments wide{CommandLineToArgvW(GetCommandLineW(), &argc)};
    if (!wide.values) kforge::cli::invalid("Could not read command line");
    std::vector<std::string> result;
    for (int i = 1; i < argc; ++i)
    {
        const auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.values[i], -1,
                                               nullptr, 0, nullptr, nullptr);
        if (count == 0) kforge::cli::invalid("Invalid Unicode argument");
        std::string utf8(static_cast<std::size_t>(count), '\0');
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.values[i], -1,
                                 utf8.data(), count, nullptr, nullptr))
            kforge::cli::invalid("Invalid Unicode argument");
        utf8.pop_back();
        result.emplace_back(std::move(utf8));
    }
    return result;
#else
    return {argv + 1, argv + argc};
#endif
}

void print(const kforge::cli::Json& value)
{
    std::cout << value.dump(-1, ' ', false, kforge::cli::Json::error_handler_t::replace) << '\n';
}
}

int main(int argc, char** argv)
{
    using namespace kforge::cli;
    kforge::util::install_crash_handlers();
    int status = 0;
    cpptrace::try_catch([&] {
        const auto invocation = parse(arguments(argc, argv));
        if (invocation.mode == Invocation::Help)
            std::cout << help();
        else if (invocation.mode == Invocation::Version)
            std::cout << "kiforge-cli " << kforge::kAppVersion << '\n';
        else
            print({{"schema_version", 1}, {"ok", true}, {"data", execute(invocation)}});
    }, [&](const Error& error) {
        print({{"schema_version", 1}, {"ok", false},
               {"error", {{"code", error.code}, {"message", error.what()}}}});
        status = error.exit_code;
    }, [&](const std::exception& error) {
        kforge::util::report_current_exception(true);
        print({{"schema_version", 1}, {"ok", false},
               {"error", {{"code", "internal_error"}, {"message", error.what()}}}});
        status = 5;
    });
    return status;
}
