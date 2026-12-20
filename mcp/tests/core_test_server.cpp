// Stand-alone host for the MCP transport and protocol code, used by
// test_core.py. It registers stub tools, so it needs neither wxWidgets nor the
// application: only Boost headers and the bundled nlohmann/json.
//
// Usage: core_test_server <token>
// Prints "PORT <n>" once listening and exits when standard input is closed.

#include <iostream>
#include <string>

#include "slic3r/GUI/Mcp/McpProtocol.hpp"
#include "slic3r/GUI/Mcp/McpServer.hpp"

using namespace Slic3r::GUI::Mcp;

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: core_test_server <token>" << std::endl;
        return 2;
    }

    ToolRegistry registry;
    registry.add(Tool{"app_status", "Stub of app_status for the transport tests.", json(),
                      [](const json &) { return json{{"application", json{{"name", "stub"}}}}; }});
    registry.add(Tool{"always_fails", "Stub that reports a tool error.", json(),
                      [](const json &) -> json { throw ToolError("No project is open."); }});
    registry.add(Tool{"picture", "Stub that returns an image.", json(),
                      [](const json &) { return json{{"width", 1}, {"_image", json{{"data", "aGVsbG8="}, {"mimeType", "image/png"}}}}; }});
    registry.add(Tool{"echo", "Stub that returns its arguments.", json{{"type", "object"}},
                      [](const json &arguments) { return json{{"arguments", arguments}}; }});

    Protocol protocol(registry, ServerInfo{"core-test", "0.0.0", "Test server."},
                      [](const std::string &line) { std::cerr << "LOG " << line << std::endl; });
    Server server(protocol, [](const std::string &line) { std::cerr << "LOG " << line << std::endl; });

    std::string  error;
    ServerConfig config;
    config.port  = 0;
    config.token = argv[1];
    if (!server.start(config, error)) {
        std::cerr << "start failed: " << error << std::endl;
        return 1;
    }
    std::cout << "PORT " << server.port() << std::endl;

    std::string line;
    while (std::getline(std::cin, line)) {}
    server.stop();
    return 0;
}
