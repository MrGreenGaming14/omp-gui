// The C++ `ToolSetMcp` (`mcp_echo.hpp`) for the Rust client of the interop suite:
//
//   loa_interop_mcp_server stdio <dir>   serves on stdin/stdout; the lines each side sent go to
//                                        `<dir>/client.jsonl` and `<dir>/server.jsonl`
//   loa_interop_mcp_server http          serves streamable HTTP; prints the URL, serves until stdin closes

#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include "loa/runtime/executor.hpp"
#include "mcp_echo.hpp"

namespace {

// Copies lines from `from` to `to`, appending each to `log`; closes `to` at the end.
void tee(int from, int to, const std::string& log) {
    std::string buffer;
    char chunk[65536];
    for (ssize_t n; (n = ::read(from, chunk, sizeof chunk)) > 0;) {
        buffer.append(chunk, static_cast<std::size_t>(n));
        for (auto nl = buffer.find('\n'); nl != std::string::npos; nl = buffer.find('\n')) {
            const std::string line = buffer.substr(0, nl + 1);
            buffer.erase(0, nl + 1);
            std::ofstream(log, std::ios::app | std::ios::binary) << line;
            for (std::size_t done = 0; done < line.size();) {
                const auto w = ::write(to, line.data() + done, line.size() - done);
                if (w <= 0) return;
                done += static_cast<std::size_t>(w);
            }
        }
    }
    ::close(to);
}

} // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    loa::runtime::Executor exec(2);
    const auto server = interop::mcp_echo_server();
    if (mode == "http") {
        auto served = server.serve_http(exec, "127.0.0.1", 0);
        if (!served) return 1;
        std::cout << served->url() << std::endl;
        std::string ignored;
        while (std::getline(std::cin, ignored)) {
        }
        return 0;
    }
    if (mode != "stdio" || argc < 3) {
        std::fputs("usage: loa_interop_mcp_server stdio <dir> | http\n", stderr);
        return 2;
    }
    const std::string dir = argv[2];
    int in[2], out[2];
    if (::pipe(in) != 0 || ::pipe(out) != 0) return 1;
    std::thread replies([&] { tee(out[0], STDOUT_FILENO, dir + "/server.jsonl"); });
    std::thread serving([&] {
        (void)server.serve(exec, in[0], out[1]);
        ::close(out[1]);
    });
    tee(STDIN_FILENO, in[1], dir + "/client.jsonl");
    serving.join();
    replies.join();
    return 0;
}
