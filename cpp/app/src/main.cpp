// `loa-qt`: the Qt desktop app.

#include <string>
#include <string_view>
#include <vector>

#include "core/application.hpp"
#include "loa/mcp/server.hpp"

int main(int argc, char** argv) {
    // `loa-qt omp-bridge …` serves omp's tools over stdio MCP to another harness; sessions
    // launch the app binary this way.
    if (argc > 1 && std::string_view(argv[1]) == "omp-bridge") {
        const std::vector<std::string> args(argv + 2, argv + argc);
        return loa::mcp::bridge::run_cli(args);
    }
    return loa::ui::run_app(argc, argv);
}
