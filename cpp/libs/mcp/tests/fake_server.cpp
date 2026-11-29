// The fixture tools served over stdio; prints a line on stderr first so tests see the stderr tail.

#include <unistd.h>

#include <cstdio>

#include "fixture.hpp"
#include "loa/mcp/server.hpp"
#include "loa/runtime/executor.hpp"

int main() {
    std::fputs("fake server starting\n", stderr);
    loa::runtime::Executor exec(1);
    auto served = loa::mcp::ToolSetMcp(fixture::tools(), "fake").serve(exec, STDIN_FILENO, STDOUT_FILENO);
    return served ? 0 : 1;
}
