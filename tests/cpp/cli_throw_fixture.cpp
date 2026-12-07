#include "cli/cli.h"

namespace kforge::cli
{
// Link the real CLI entry point and parser with a failing command runner.
[[gnu::noinline]] Json execute(const Invocation&)
{
    throw std::runtime_error("injected command failure");
}
}
