#include "util/stacktrace.h"
#include "util/logger.h"
#include "version.h"
#include <cpptrace/cpptrace.hpp>
#include <cpptrace/from_current.hpp>
#include <atomic>
#include <csignal>
#include <exception>
#include <mutex>
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#ifdef __APPLE__
// macOS 15 SDK gates the deprecated <ucontext.h> routines behind _XOPEN_SOURCE,
// but the ucontext_t type used here is still available from <sys/ucontext.h>.
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <dlfcn.h>
#include <sys/mman.h>
#include <algorithm>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#elif defined(__linux__)
#include <link.h>
#include <cstring>
#endif
#endif

namespace kforge::util
{
namespace
{
#ifdef _WIN32
using Destination = HANDLE;
const Destination invalid = INVALID_HANDLE_VALUE;
#else
using Destination = int;
constexpr Destination invalid = -1;
#endif
std::atomic<Destination> crash_file{invalid};
static_assert(decltype(crash_file)::is_always_lock_free);
std::atomic_flag reporting = ATOMIC_FLAG_INIT;
std::uintptr_t image_base{};
#ifdef __APPLE__
char image_uuid[33]{};
#elif defined(__linux__)
char build_id[65]{};

int read_main_build_id(dl_phdr_info* image, size_t, void*)
{
    if (image->dlpi_name && *image->dlpi_name) return 0;
    for (unsigned i = 0; i < image->dlpi_phnum; ++i)
    {
        const auto& segment = image->dlpi_phdr[i];
        if (segment.p_type != PT_NOTE) continue;
        const auto* data = reinterpret_cast<const unsigned char*>(image->dlpi_addr + segment.p_vaddr);
        size_t remaining = segment.p_memsz;
        while (remaining >= sizeof(ElfW(Nhdr)))
        {
            ElfW(Nhdr) note{};
            std::memcpy(&note, data, sizeof(note));
            data += sizeof(note);
            remaining -= sizeof(note);
            const size_t name = (size_t(note.n_namesz) + 3) & ~size_t(3);
            const size_t desc = (size_t(note.n_descsz) + 3) & ~size_t(3);
            if (name > remaining || desc > remaining - name) break;
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                std::memcmp(data, "GNU", 4) == 0 && note.n_descsz <= (sizeof(build_id) - 1) / 2)
            {
                for (size_t j = 0; j < note.n_descsz; ++j)
                {
                    build_id[2*j] = "0123456789abcdef"[data[name+j] >> 4];
                    build_id[2*j+1] = "0123456789abcdef"[data[name+j] & 15];
                }
                return 1;
            }
            data += name + desc;
            remaining -= name + desc;
        }
    }
    return 1;
}
#endif

void write_record(std::string_view bytes) noexcept
{
    const auto output = crash_file.load(std::memory_order_acquire);
#ifdef _WIN32
    for (auto handle : {output, GetStdHandle(STD_ERROR_HANDLE)})
    {
        DWORD written{};
        if (handle && handle != invalid)
            WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    }
#else
    for (int fd : {output, STDERR_FILENO})
    {
        if (fd < 0) continue;
        auto remaining = bytes;
        while (!remaining.empty())
        {
            auto n = write(fd, remaining.data(), remaining.size());
            if (n <= 0) break;
            remaining.remove_prefix(static_cast<size_t>(n));
        }
    }
#endif
}

// One bounded record. Avoid streams, allocation and locale in fault handlers.
struct Record
{
    char data[384]{};
    size_t size{};
    void append(std::string_view value) noexcept
    {
        for (char c : value) if (size < sizeof(data)) data[size++] = c;
    }
    void number(std::uintptr_t n, unsigned base = 10) noexcept
    {
        char reversed[32];
        unsigned count{};
        do { reversed[count++] = "0123456789abcdef"[n % base]; n /= base; } while (n);
        while (count) append({&reversed[--count], 1});
    }
    void finish() noexcept { append("\n"); write_record({data,size}); }
};

Record header(std::string_view event) noexcept
{
    Record r;
    r.append("version="); r.append(kAppVersion); r.append(" event="); r.append(event);
    r.append(" pid=");
#ifdef _WIN32
    r.number(GetCurrentProcessId()); r.append(" tid="); r.number(GetCurrentThreadId());
#else
    r.number(getpid()); r.append(" tid=");
#ifdef __APPLE__
    r.number(reinterpret_cast<std::uintptr_t>(pthread_self()));
#else
    r.number(static_cast<std::uintptr_t>(pthread_self()));
#endif
#endif
    return r;
}

#ifdef _WIN32
LPTOP_LEVEL_EXCEPTION_FILTER previous_filter{};
LONG WINAPI handle_seh(EXCEPTION_POINTERS* fault)
{
    // MinGW uses a private SEH code for C++ exceptions. Its CRT filter
    // establishes the active exception before invoking std::terminate.
    if (fault->ExceptionRecord->ExceptionCode == 0x20474343 && previous_filter)
        return previous_filter(fault);
    if (!reporting.test_and_set())
    {
        auto r = header("seh");
        r.append(" ExceptionCode=0x"); r.number(fault->ExceptionRecord->ExceptionCode,16);
        r.append(" ExceptionAddress=0x"); r.number(reinterpret_cast<std::uintptr_t>(fault->ExceptionRecord->ExceptionAddress),16);
        r.append(" Rip=0x"); r.number(fault->ContextRecord->Rip,16);
        r.append(" image_base=0x"); r.number(image_base,16);
        r.finish();
        try
        {
            auto context = *fault->ContextRecord;
            STACKFRAME64 frame{};
            frame.AddrPC = {context.Rip, 0, AddrModeFlat};
            frame.AddrStack = {context.Rsp, 0, AddrModeFlat};
            frame.AddrFrame = {context.Rbp, 0, AddrModeFlat};
            cpptrace::raw_trace raw;
            raw.frames.push_back(context.Rip);
            for (int i = 1; i < 48; ++i)
            {
                if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(),
                                 &frame, &context, nullptr, SymFunctionTableAccess64,
                                 SymGetModuleBase64, nullptr) || !frame.AddrPC.Offset) break;
                if (frame.AddrPC.Offset != raw.frames.back())
                    raw.frames.push_back(frame.AddrPC.Offset);
            }
            write_record("source=seh_context\n");
            write_record(raw.resolve().to_string());
        }
        catch (...) { }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
void handle_abort(int)
{
    if (!reporting.test_and_set()) { auto r = header("abort"); r.append(" signal=SIGABRT"); r.finish(); }
}
#else
void handle_signal(int sig, siginfo_t* info, void* context)
{
    if (!reporting.test_and_set())
    {
        auto r = header("signal");
        r.append(" signal=");
        if (sig == SIGABRT) r.append("SIGABRT"); else r.number(sig);
        if (sig != SIGABRT && info && info->si_code > 0)
        {
            r.append(" si_addr=0x"); r.number(reinterpret_cast<std::uintptr_t>(info->si_addr),16);
        }
        auto* uc = static_cast<ucontext_t*>(context);
        r.append(" pc=0x");
#if defined(__APPLE__) && defined(__aarch64__)
        r.number(uc->uc_mcontext->__ss.__pc,16);
#elif defined(__APPLE__)
        r.number(uc->uc_mcontext->__ss.__rip,16);
#else
        r.number(uc->uc_mcontext.gregs[REG_RIP],16);
#endif
        r.append(" image_base=0x"); r.number(image_base,16);
#ifdef __APPLE__
        r.append(" uuid="); r.append(image_uuid);
#elif defined(__linux__)
        r.append(" build_id="); r.append(build_id);
#endif
        r.finish();
    }
    sigset_t set;
    sigemptyset(&set); sigaddset(&set,sig);
    sigprocmask(SIG_UNBLOCK,&set,nullptr);
    raise(sig);
    _exit(128 + sig);
}
#endif
}

std::string capture_stacktrace(std::size_t skip)
{
    return cpptrace::generate_trace(skip + 1, 48).to_string();
}

void log_error_trace(std::string_view message, std::source_location location)
{
    log_error{location}("{}", message);
    try { log_error{location}("{}", capture_stacktrace()); }
    catch (...) { }
}

void report_current_exception(bool to_stderr) noexcept
{
    try
    {
        const auto trace = cpptrace::from_current_exception().to_string();
        if (to_stderr) fmt::println(stderr, "{}", trace);
        else log_error{}("{}", trace);
    }
    catch (...) { }
}

void set_crash_log_path(const std::filesystem::path& path)
{
    // Publish once. The handle remains valid until the process exits.
    if (crash_file.load() != invalid) return;
#ifdef _WIN32
    auto fd = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
    auto fd = open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
#endif
    auto expected = invalid;
    if (fd != invalid && !crash_file.compare_exchange_strong(expected,fd))
    {
#ifdef _WIN32
        CloseHandle(fd);
#else
        close(fd);
#endif
    }
}

#ifndef _WIN32
void install_thread_altstack() noexcept
{
    struct ThreadStack
    {
        void* memory = MAP_FAILED;
        size_t size{};
        ThreadStack() noexcept
        {
            stack_t current{};
            if (sigaltstack(nullptr, &current) != 0 || !(current.ss_flags & SS_DISABLE)) return;
            size = std::max<size_t>(SIGSTKSZ, 256 * 1024);
            memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (memory == MAP_FAILED) return;
            stack_t stack{};
            stack.ss_sp = memory;
            stack.ss_size = size;
            if (sigaltstack(&stack, nullptr) != 0)
            {
                munmap(memory, size);
                memory = MAP_FAILED;
            }
        }
        ~ThreadStack()
        {
            if (memory == MAP_FAILED) return;
            stack_t current{};
            if (sigaltstack(nullptr, &current) != 0) return;
            if (current.ss_sp == memory)
            {
                stack_t disabled{};
                disabled.ss_flags = SS_DISABLE;
                if (sigaltstack(&disabled, nullptr) != 0) return;
            }
            munmap(memory, size);
        }
    };
    thread_local ThreadStack stack;
}
#endif

void install_crash_handlers()
{
    static std::once_flag installed;
    std::call_once(installed, [] {
#ifdef _WIN32
        image_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        ULONG reserve = 64 * 1024;
        SetThreadStackGuarantee(&reserve);
        previous_filter = SetUnhandledExceptionFilter(handle_seh);
        std::signal(SIGABRT,handle_abort);
        _set_purecall_handler([] { std::abort(); });
        _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
            std::abort();
        });
#else
        Dl_info image{};
        if (dladdr(reinterpret_cast<void*>(&install_crash_handlers), &image))
            image_base = reinterpret_cast<std::uintptr_t>(image.dli_fbase);
#ifdef __APPLE__
        const auto* mach = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));
        auto* command = reinterpret_cast<const load_command*>(mach + 1);
        for (uint32_t i = 0; i < mach->ncmds; ++i)
        {
            if (command->cmd == LC_UUID)
            {
                const auto* uuid = reinterpret_cast<const uuid_command*>(command)->uuid;
                for (unsigned j = 0; j < 16; ++j)
                {
                    image_uuid[2*j] = "0123456789abcdef"[uuid[j] >> 4];
                    image_uuid[2*j+1] = "0123456789abcdef"[uuid[j] & 15];
                }
                break;
            }
            command = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(command) + command->cmdsize);
        }
#elif defined(__linux__)
        dl_iterate_phdr(read_main_build_id, nullptr);
#endif
        install_thread_altstack();
        struct sigaction action{};
        action.sa_sigaction = handle_signal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
        for (auto sig : {SIGSEGV,SIGABRT,SIGFPE,SIGILL,SIGBUS})
            sigaction(sig,&action,nullptr);
#endif
        std::set_terminate([] {
            if (reporting.test_and_set()) std::_Exit(1);
            header("terminate").finish();
#ifdef KFORGE_TEST_TRACE_FAILURE
            if (std::getenv("KFORGE_TEST_MINIMAL_REPORT")) std::abort();
#endif
#ifndef _WIN32
            // The process is already terminating. Make the diagnostic deadline
            // effective even if application code previously masked SIGALRM.
            struct sigaction timeout{};
            timeout.sa_handler = SIG_DFL;
            sigemptyset(&timeout.sa_mask);
            sigaction(SIGALRM, &timeout, nullptr);
            sigset_t alarm_set;
            sigemptyset(&alarm_set);
            sigaddset(&alarm_set, SIGALRM);
            pthread_sigmask(SIG_UNBLOCK, &alarm_set, nullptr);
            alarm(3);
#endif
            try
            {
                if (auto exception = std::current_exception()) std::rethrow_exception(exception);
            }
            catch (const std::exception& e) { write_record(e.what()); write_record("\n"); }
            catch (...) { }
            try { write_record("source=terminate_handler\n"); write_record(capture_stacktrace()); }
            catch (...) { }
            std::abort();
        });
    });
}
}
