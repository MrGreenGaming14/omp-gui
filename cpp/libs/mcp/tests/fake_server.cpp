// The fake MCP server on stdio, one JSON-RPC message per line. With `LOA_MCP_FAKE_LOG` set, each
// line read is appended to that file as it came.

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

#include "fake.hpp"

int main() {
    namespace json = loa::runtime::json;
    fake::Fake server;
    auto send = [](const json::Value& message) { std::cout << json::dump(message) << '\n' << std::flush; };
    std::string line;
    while (std::getline(std::cin, line)) {
        if (const char* log = std::getenv("LOA_MCP_FAKE_LOG")) std::ofstream(log, std::ios::app | std::ios::binary) << line << '\n';
        auto message = json::parse(line);
        if (!message) continue;
        if (auto reply = server.handle(*message, send)) send(*reply);
    }
    return 0;
}
