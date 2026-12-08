# launcher

A zero-dependency, header-only C++23 service orchestration and lifecycle library.

- **Pure lvalue core (`launcher::Launcher`)**: stores non-owning references (`std::reference_wrapper`) with compile-time dependency injection, forward declaration-order startup (`build`), and reverse LIFO shutdown (`destroy`), rejecting raw rvalues at compile time.
- **Two safe ownership adapters**:
  - `launcher::ServiceHost`: RAII type-erased scope host (`own(T&&)` / `emplace<T>(args...)`) that turns rvalues or non-movable types into address-stable lvalue references with strict LIFO destruction.
  - `launcher::make_launcher(...)` / `launcher::ManagedLauncher`: combines ordered slot storage (`own(T&&)`, `emplace<T>(args...)`, and borrowed lvalues) with `Launcher` in a single movable handle, guaranteeing left-to-right construction and right-to-left `destroy()` followed by right-to-left `~T()`.
- **Flexible service contract**:
  - `build(...)` and `destroy()` may be **non-static member functions** or **static functions**.
  - Return types may be `void` or `std::expected<void, E>` (automatically deduced across all services in the `Launcher`, allowing `void` and `std::expected<void, E>` services to mix).
  - Services without `build` act as pure dependencies; services without `destroy` require no cleanup.

## Requirements

- C++23 compiler with `<expected>` support (GCC 14+, Clang 18+ / Apple Clang 16+, MSVC 19.36+).
- No third-party dependencies.

## Quick Start

### 1. Pure lvalue `Launcher`

```cpp
#include <launcher/launcher.hpp>

struct Config { int port = 8080; };

struct Logger {
    void build() {}
    void destroy() {}
};

struct HttpServer {
    bool running = false;
    std::expected<void, std::string> build(const Config& cfg, Logger&) {
        if (cfg.port <= 0) return std::unexpected("invalid port");
        running = true;
        return {};
    }
    void destroy() { running = false; }
};

int main() {
    const Config cfg{};
    Logger logger;
    HttpServer server;

    launcher::Launcher l(cfg, logger, server); // rvalues are rejected at compile time
    auto res = l.launch_all();
    if (!res) {
        if (launcher::failed_by<HttpServer>(res)) {
            // inspect res.error()
        }
        return 1;
    }
} // ~Launcher() runs destroy() in reverse order: server -> logger
```

### 2. Scope host adapter (`launcher::ServiceHost`)

```cpp
Config cfg{};
launcher::ServiceHost host;

launcher::Launcher l{
    cfg,
    host.emplace<Logger>(),
    host.own(DbService{"app.db"}),
    host.emplace<NonMovableApiServer>()
};
```

### 3. Composed adapter (`launcher::make_launcher` + `own` / `emplace`)

```cpp
Config cfg{};
auto l = launcher::make_launcher(
    cfg,                                  // borrowed lvalue
    launcher::emplace<Logger>(),          // constructed in-place in left-to-right order
    launcher::own(DbService{"app.db"}),   // moved into heap-owned stable slot
    launcher::emplace<NonMovableApiServer>()
);
auto res = l.launch_all();
```

## Build & Test

### CMake

```sh
cmake -S libs/launcher -B build-launcher
cmake --build build-launcher
ctest --test-dir build-launcher --output-on-failure
```

### xmake

```sh
xmake -P libs/launcher f -y
xmake -P libs/launcher test -v
```

## License

[MIT](LICENSE)
