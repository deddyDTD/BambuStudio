#ifndef slic3r_GUI_Mcp_McpServer_hpp_
#define slic3r_GUI_Mcp_McpServer_hpp_

// HTTP transport of the MCP server ("Streamable HTTP", JSON responses only).
// Listens on the IPv4 loopback address and nowhere else.

#include <memory>
#include <string>

#include "McpProtocol.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

struct ServerConfig
{
    // 0 lets the system pick a free port (used by the tests).
    unsigned short port{0};
    // Required in every request as "Authorization: Bearer <token>".
    std::string token;
};

// What the transport answers, independent of the socket code.
struct HttpReply
{
    unsigned    status{200};
    std::string content_type;
    std::string body;
    // Value of the "Allow" header for 405 replies.
    std::string allow;
    bool        www_authenticate{false};
};

struct HttpRequestView
{
    std::string method;
    std::string target;
    std::string host;
    bool        has_origin{false};
    std::string origin;
    std::string authorization;
    std::string content_type;
    bool        has_protocol_version{false};
    std::string protocol_version;
    std::string body;
};

// Applies the access rules and passes the message to the protocol handler.
HttpReply handle_http_request(const HttpRequestView &request, const std::string &token, const Protocol &protocol);

class Server
{
public:
    static constexpr const char *EndpointPath = "/mcp";

    explicit Server(const Protocol &protocol, LogFn log = {});
    ~Server();

    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    // Returns false and fills error when the server cannot listen on the
    // loopback address, or when the token is empty.
    bool start(const ServerConfig &config, std::string &error);
    void stop();

    bool           is_running() const;
    unsigned short port() const;

private:
    struct Runtime;
    const Protocol &         m_protocol;
    LogFn                    m_log;
    std::unique_ptr<Runtime> m_runtime;
};

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
