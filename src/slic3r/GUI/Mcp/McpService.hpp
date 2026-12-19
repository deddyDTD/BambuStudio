#ifndef slic3r_GUI_Mcp_McpService_hpp_
#define slic3r_GUI_Mcp_McpService_hpp_

// Owns the MCP server inside the application: reads its settings, registers
// the tools and starts and stops the listener. Off unless the user enabled it.

#include <memory>
#include <string>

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

    // Call on the UI thread once the main window exists, and again whenever
    // the setting changes. Starts the server when "mcp_server_enabled" is true
    // in the application configuration and stops it otherwise.
    void apply_settings();
    // Call on the UI thread before the application objects are destroyed.
    void stop();
    bool is_running() const;

    // Address of the endpoint and the access token, for the user to copy into
    // a client. Returns false when the server is not running.
    bool connection_info(std::string &url, std::string &token) const;
    // Why the last attempt to start failed, or empty.
    const std::string &last_error() const { return m_last_error; }

private:
    void start();

    struct Impl;
    std::unique_ptr<Impl> p;
    std::string           m_last_error;
};

// The one instance, owned by the application process.
Service &service();

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
