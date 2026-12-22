#include "McpService.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <string>

#include <boost/log/trivial.hpp>
#include <openssl/rand.h>
#include <wx/thread.h>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/GUI_App.hpp"

#include "McpProtocol.hpp"
#include "McpServer.hpp"
#include "McpTools.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

// Keys in the "app" section of the application configuration file.
const char *const ConfigEnabled = "mcp_server_enabled";
const char *const ConfigPort    = "mcp_server_port";
const char *const ConfigToken   = "mcp_server_token";

constexpr unsigned short DefaultPort       = 17381;
constexpr std::size_t    TokenRandomBytes = 32;

// Never include the token in a log line.
void log_line(const std::string &line)
{
    BOOST_LOG_TRIVIAL(info) << "MCP: " << line;
}

std::string generate_token()
{
    unsigned char bytes[TokenRandomBytes];
    if (RAND_bytes(bytes, static_cast<int>(sizeof(bytes))) != 1)
        return std::string();
    static const char digits[] = "0123456789abcdef";
    std::string       token;
    token.reserve(2 * sizeof(bytes));
    for (unsigned char value : bytes) {
        token.push_back(digits[value >> 4]);
        token.push_back(digits[value & 0x0f]);
    }
    return token;
}

unsigned short read_port(const AppConfig &config)
{
    const std::string text = config.get(ConfigPort);
    if (text.empty())
        return DefaultPort;
    char *     end   = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || value < 1024 || value > 65535) {
        log_line("ignoring invalid mcp_server_port, using the default");
        return DefaultPort;
    }
    return static_cast<unsigned short>(value);
}

// Posts work to the UI thread and waits for it. Gives up when the application
// starts closing, so that stopping the server never waits on a blocked tool.
json run_on_ui_thread(const std::shared_ptr<std::atomic<bool>> &stopping, std::function<json()> work)
{
    if (wxThread::IsMain())
        return work();

    auto              task   = std::make_shared<std::packaged_task<json()>>(std::move(work));
    std::future<json> result = task->get_future();
    wxGetApp().CallAfter([task, stopping] {
        if (!stopping->load())
            (*task)();
    });

    while (result.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
        if (stopping->load())
            throw ToolError("Bambu Studio is closing.");
    }
    return result.get();
}

} // namespace

struct Service::Impl
{
    std::shared_ptr<std::atomic<bool>> stopping{std::make_shared<std::atomic<bool>>(false)};
    ToolRegistry                       registry;
    std::unique_ptr<Protocol>          protocol;
    std::unique_ptr<Server>            server;
    std::string                        token;
};

Service::Service() = default;

Service::~Service()
{
    stop();
}

Service &service()
{
    static Service instance;
    return instance;
}

void Service::apply_settings()
{
    const AppConfig *config  = wxGetApp().app_config;
    const bool       enabled = config != nullptr && config->get(ConfigEnabled) == "true";
    if (enabled && !p)
        start();
    else if (!enabled && p)
        stop();
}

void Service::start()
{
    m_last_error.clear();
    AppConfig *config = wxGetApp().app_config;

    std::string token = config->get(ConfigToken);
    if (token.size() < 2 * TokenRandomBytes) {
        token = generate_token();
        if (token.empty()) {
            m_last_error = "Cannot generate an access token.";
            BOOST_LOG_TRIVIAL(error) << "MCP: cannot generate an access token, the server stays off";
            return;
        }
        config->set(ConfigToken, token);
        config->save();
        log_line("generated a new access token and stored it in the application configuration");
    }

    auto impl      = std::make_unique<Impl>();
    auto stopping  = impl->stopping;
    register_app_tools(impl->registry, [stopping](std::function<json()> work) { return run_on_ui_thread(stopping, std::move(work)); });

    ServerInfo info;
    info.name         = "bambustudio-mcp";
    info.version      = SLIC3R_VERSION;
    info.instructions = "Tools to inspect and drive the running Bambu Studio window. Call app_status first, then project_info. "
                        "Objects, parts, instances, plates and filament slots are counted from 1. Files can be read and written "
                        "only inside the folders file_list returns. Slicing, arranging and orienting run in the background: wait "
                        "with slice_status or app_status. Tools that change the project can be undone with undo. To colour an object, add "
                        "filament slots, look at it with view_render (use focus and zoom for details), pass the frame object it returns to "
                        "the paint_view tools, and look again. Try a painting with dry_run before doing it, use only_over to clean one colour "
                        "without touching the next, and paint_info with islands to find stains. For supports: support_check tells where an "
                        "object hangs over, slice_result reports the warnings of a slice, and the painting tools take support in place of "
                        "filament.";
    impl->protocol    = std::make_unique<Protocol>(impl->registry, std::move(info), log_line);
    impl->server      = std::make_unique<Server>(*impl->protocol, log_line);

    ServerConfig server_config;
    server_config.port  = read_port(*config);
    server_config.token = token;

    std::string error;
    if (!impl->server->start(server_config, error)) {
        m_last_error = error;
        BOOST_LOG_TRIVIAL(error) << "MCP: " << error;
        return;
    }
    impl->token = token;
    p           = std::move(impl);
}

void Service::stop()
{
    if (!p)
        return;
    p->stopping->store(true);
    p->server->stop();
    p.reset();
}

bool Service::is_running() const
{
    return p != nullptr && p->server != nullptr && p->server->is_running();
}

bool Service::connection_info(std::string &url, std::string &token) const
{
    if (!is_running())
        return false;
    url   = "http://127.0.0.1:" + std::to_string(p->server->port()) + Server::EndpointPath;
    token = p->token;
    return true;
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
