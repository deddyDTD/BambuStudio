#include "McpProtocol.hpp"

#include <algorithm>
#include <array>

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

// Newest first. The differences between these revisions do not affect the
// subset implemented here (initialize, ping, tools/list, tools/call).
const std::array<const char *, 3> SupportedVersions = {"2025-11-25", "2025-06-18", "2025-03-26"};

json make_result(const json &id, json result)
{
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json tool_text_result(const std::string &text, bool is_error)
{
    return json{{"content", json::array({json{{"type", "text"}, {"text", text}}})}, {"isError", is_error}};
}

bool starts_with(const std::string &text, const char *prefix)
{
    return text.rfind(prefix, 0) == 0;
}

} // namespace

std::string dump_json(const json &value, int indent)
{
    return value.dump(indent, ' ', false, json::error_handler_t::replace);
}

void ToolRegistry::add(Tool tool)
{
    if (tool.name.empty())
        throw std::invalid_argument("MCP tool without a name");
    if (find(tool.name) != nullptr)
        throw std::invalid_argument("MCP tool registered twice: " + tool.name);
    if (!tool.handler)
        throw std::invalid_argument("MCP tool without a handler: " + tool.name);
    if (!tool.input_schema.is_object())
        tool.input_schema = json{{"type", "object"}, {"properties", json::object()}, {"additionalProperties", false}};
    m_tools.push_back(std::move(tool));
}

const Tool *ToolRegistry::find(const std::string &name) const
{
    auto it = std::find_if(m_tools.begin(), m_tools.end(), [&name](const Tool &tool) { return tool.name == name; });
    return it == m_tools.end() ? nullptr : &*it;
}

Protocol::Protocol(const ToolRegistry &registry, ServerInfo info, LogFn log)
    : m_registry(registry), m_info(std::move(info)), m_log(std::move(log))
{}

json Protocol::make_error(const json &id, int code, const std::string &message)
{
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", json{{"code", code}, {"message", message}}}};
}

bool Protocol::is_supported_version(const std::string &version)
{
    return std::any_of(SupportedVersions.begin(), SupportedVersions.end(),
                       [&version](const char *supported) { return version == supported; });
}

const char *Protocol::latest_version()
{
    return SupportedVersions.front();
}

void Protocol::log(const std::string &line) const
{
    if (m_log)
        m_log(line);
}

std::optional<json> Protocol::handle(const json &message) const
{
    if (!message.is_object())
        return make_error(nullptr, ErrorInvalidRequest, "A JSON-RPC message must be an object.");

    const auto id_it     = message.find("id");
    const bool has_id    = id_it != message.end();
    const auto method_it = message.find("method");

    if (method_it == message.end()) {
        // A response to a request of ours. This server sends none; ignore it.
        if (message.contains("result") || message.contains("error"))
            return std::nullopt;
        return make_error(has_id ? *id_it : json(nullptr), ErrorInvalidRequest, "Missing \"method\".");
    }

    if (has_id && !id_it->is_string() && !id_it->is_number())
        return make_error(nullptr, ErrorInvalidRequest, "\"id\" must be a string or a number.");

    const json id = has_id ? *id_it : json(nullptr);

    if (message.value("jsonrpc", json(nullptr)) != json("2.0") || !method_it->is_string()) {
        if (!has_id)
            return std::nullopt;
        return make_error(id, ErrorInvalidRequest, "Expected \"jsonrpc\": \"2.0\" and a string \"method\".");
    }

    const std::string method = method_it->get<std::string>();

    // Notifications never get a reply, known or not.
    if (!has_id)
        return std::nullopt;

    json params = json::object();
    if (auto it = message.find("params"); it != message.end()) {
        if (!it->is_object())
            return make_error(id, ErrorInvalidParams, "\"params\" must be an object.");
        params = *it;
    }

    if (method == "initialize")
        return make_result(id, initialize(params));
    if (method == "ping")
        return make_result(id, json::object());
    if (method == "tools/list")
        return make_result(id, list_tools());
    if (method == "tools/call") {
        int         error_code = 0;
        std::string error_message;
        json        result = call_tool(params, error_code, error_message);
        if (error_code != 0)
            return make_error(id, error_code, error_message);
        return make_result(id, std::move(result));
    }
    if (starts_with(method, "notifications/"))
        return make_error(id, ErrorInvalidRequest, "A notification must not carry an \"id\".");

    return make_error(id, ErrorMethodNotFound, "Method not found: " + method);
}

json Protocol::initialize(const json &params) const
{
    std::string requested;
    if (auto it = params.find("protocolVersion"); it != params.end() && it->is_string())
        requested = it->get<std::string>();

    json result{{"protocolVersion", is_supported_version(requested) ? requested : std::string(latest_version())},
                {"capabilities", json{{"tools", json{{"listChanged", false}}}}},
                {"serverInfo", json{{"name", m_info.name}, {"version", m_info.version}}}};
    if (!m_info.instructions.empty())
        result["instructions"] = m_info.instructions;
    return result;
}

json Protocol::list_tools() const
{
    json tools = json::array();
    for (const Tool &tool : m_registry.tools())
        tools.push_back(json{{"name", tool.name}, {"description", tool.description}, {"inputSchema", tool.input_schema}});
    return json{{"tools", std::move(tools)}};
}

json Protocol::call_tool(const json &params, int &error_code, std::string &error_message) const
{
    const auto name_it = params.find("name");
    if (name_it == params.end() || !name_it->is_string()) {
        error_code    = ErrorInvalidParams;
        error_message = "tools/call needs a string \"name\".";
        return {};
    }
    const std::string name = name_it->get<std::string>();

    json arguments = json::object();
    if (auto it = params.find("arguments"); it != params.end() && !it->is_null()) {
        if (!it->is_object()) {
            error_code    = ErrorInvalidParams;
            error_message = "\"arguments\" must be an object.";
            return {};
        }
        arguments = *it;
    }

    const Tool *tool = m_registry.find(name);
    if (tool == nullptr) {
        // The name comes from the client: keep it out of the log.
        log("tool call refused: unknown tool");
        error_code    = ErrorInvalidParams;
        error_message = "Unknown tool: " + name + ". Call tools/list to see the available tools.";
        return {};
    }

    try {
        json result = tool->handler(arguments);
        // A tool returns a picture under the reserved key "_image" ({"data": base64, "mimeType": ...}).
        // It is sent as an image content block and kept out of the text and of the structured result.
        json image;
        if (result.is_object()) {
            if (auto it = result.find("_image"); it != result.end()) {
                image = std::move(*it);
                result.erase(it);
            }
        }
        json reply = tool_text_result(dump_json(result, 2), false);
        if (image.is_object() && image.contains("data") && image.at("data").is_string()) {
            const std::string mime = image.contains("mimeType") && image.at("mimeType").is_string() ? image.at("mimeType").get<std::string>() : std::string("image/png");
            reply["content"].push_back(json{{"type", "image"}, {"data", image.at("data")}, {"mimeType", mime}});
        }
        if (result.is_object())
            reply["structuredContent"] = std::move(result);
        log("tool=" + name + " outcome=ok");
        return reply;
    } catch (const ToolError &error) {
        log("tool=" + name + " outcome=error");
        return tool_text_result(error.what(), true);
    } catch (const std::exception &error) {
        log("tool=" + name + " outcome=internal_error");
        return tool_text_result(std::string("The tool failed unexpectedly: ") + error.what(), true);
    }
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
