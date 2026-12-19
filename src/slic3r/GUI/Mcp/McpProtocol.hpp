#ifndef slic3r_GUI_Mcp_McpProtocol_hpp_
#define slic3r_GUI_Mcp_McpProtocol_hpp_

// Model Context Protocol message handling: JSON-RPC 2.0 dispatch and the tool
// registry. This file and McpServer do not depend on wxWidgets or on the
// application, so they can be built and tested on their own.

#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

using json = nlohmann::json;

// Thrown by a tool handler to report a failure the caller can act on. The
// message is returned to the client as a tool result with isError set.
class ToolError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

struct Tool
{
    std::string name;
    // Written for a model: what the tool returns and when to call it.
    std::string description;
    // JSON Schema of the "arguments" object.
    json input_schema;
    // Returns the structured result. May throw ToolError.
    std::function<json(const json &arguments)> handler;
};

class ToolRegistry
{
public:
    // Throws std::invalid_argument on an empty or duplicate name.
    void                     add(Tool tool);
    const Tool *             find(const std::string &name) const;
    const std::vector<Tool> &tools() const { return m_tools; }

private:
    std::vector<Tool> m_tools;
};

struct ServerInfo
{
    std::string name;
    std::string version;
    // Optional hint for the client, returned by "initialize".
    std::string instructions;
};

// Receives one line per event worth recording. Must not be given secrets.
using LogFn = std::function<void(const std::string &line)>;

class Protocol
{
public:
    Protocol(const ToolRegistry &registry, ServerInfo info, LogFn log = {});

    // Handles one JSON-RPC message. Returns no value when the message needs no
    // reply (a notification, or a response sent by the client).
    std::optional<json> handle(const json &message) const;

    static json        make_error(const json &id, int code, const std::string &message);
    static bool        is_supported_version(const std::string &version);
    static const char *latest_version();

    // JSON-RPC 2.0 error codes.
    static constexpr int ErrorParse      = -32700;
    static constexpr int ErrorInvalidRequest  = -32600;
    static constexpr int ErrorMethodNotFound = -32601;
    static constexpr int ErrorInvalidParams   = -32602;

private:
    json initialize(const json &params) const;
    json list_tools() const;
    // Returns the result, or sets error_code and error_message.
    json call_tool(const json &params, int &error_code, std::string &error_message) const;
    void log(const std::string &line) const;

    const ToolRegistry &m_registry;
    ServerInfo          m_info;
    LogFn               m_log;
};

// Serialises without throwing on text that is not valid UTF-8.
std::string dump_json(const json &value, int indent = -1);

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
