#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>
#include "util/stacktrace.h"
#include <cpptrace/from_current.hpp>
#include <stdexcept>
#include <cstdlib>
#include <csignal>
#ifdef _WIN32
#include <windows.h>
#else
#include <thread>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace
{
[[gnu::noinline]] std::string capture_helper()
{
    auto frames = kforge::util::capture_stacktrace(0);
    if (frames.empty()) throw std::runtime_error("empty stacktrace");
    return frames;
}
#ifndef _WIN32
TEST_CASE("a worker can repeatedly request its own alternate signal stack")
{
    bool configured = false;
    std::thread worker([&] {
        kforge::util::install_thread_altstack();
        stack_t first{};
        if (sigaltstack(nullptr, &first) || (first.ss_flags & SS_DISABLE)) return;
        kforge::util::install_thread_altstack();
        stack_t second{};
        configured = sigaltstack(nullptr, &second) == 0 && second.ss_sp == first.ss_sp
                  && second.ss_size >= static_cast<size_t>(MINSIGSTKSZ);
    });
    worker.join();
    CHECK(configured);
}
#endif

[[gnu::noinline]] void throw_helper() { throw std::runtime_error("boom"); }
[[gnu::noinline]] void fault_helper(volatile char* page) { *page = 1; }
}

int main(int argc, char** argv)
{
    if (argc == 3 && std::string_view(argv[1]).starts_with("--crash-mode="))
    {
        kforge::util::install_crash_handlers();
        kforge::util::set_crash_log_path(argv[2]);
        std::string_view mode = argv[1];
#ifdef _WIN32
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
        if (mode == "--crash-mode=terminate") throw_helper();
        if (mode == "--crash-mode=abort") std::abort();
        if (mode == "--crash-mode=segfault")
        {
#ifdef _WIN32
            void* page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
            if (!page) return 2;
#else
            void* page = mmap(nullptr, sysconf(_SC_PAGESIZE), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (page == MAP_FAILED) return 2;
#endif
            fault_helper(static_cast<volatile char*>(page));
        }
        return 2;
    }
    return doctest::Context(argc, argv).run();
}
TEST_CASE("capture and exception traces identify their source")
{
    const auto frames = capture_helper();
    CHECK(frames.find("capture_helper") != frames.npos);
    CHECK(frames.find("test_stacktrace.cpp:") != frames.npos);
    std::string origin;
    cpptrace::try_catch([] { throw_helper(); }, [&](const std::exception&) {
        origin = cpptrace::from_current_exception().to_string();
    });
    INFO("Captured exception trace: ", origin);
    CHECK(origin.find("throw_helper") != origin.npos);
}
