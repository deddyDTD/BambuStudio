#ifndef slic3r_GUI_Mcp_McpService_hpp_
#define slic3r_GUI_Mcp_McpService_hpp_

// Owns the MCP server inside the application: reads its settings, registers
// the tools and starts and stops the listener. Off unless the user enabled it.

#include <memory>

namespace Slic3r {
namespace GUI {
namespace Mcp {

class Service
{
public:
    Service();
    ~Service();

    Service(const Service &) = delete;
    Service &operator=(const Service &) = delete;

    // Call on the UI thread once the main window exists. Does nothing unless
    // "mcp_server_enabled" is true in the application configuration.
    void start_if_enabled();
    // Call on the UI thread before the application objects are destroyed.
    void stop();
    bool is_running() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p;
};

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
