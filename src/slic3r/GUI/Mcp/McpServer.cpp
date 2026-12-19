#include "McpServer.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <optional>
#include <thread>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace asio  = boost::asio;
namespace beast = boost::beast;
namespace http  = boost::beast::http;
using tcp       = boost::asio::ip::tcp;

namespace {

constexpr std::size_t MaxBodyBytes = 4 * 1024 * 1024;
constexpr auto        ReadTimeout   = std::chrono::seconds(60);
constexpr auto        WriteTimeout  = std::chrono::seconds(30);

std::string to_string(beast::string_view text)
{
    return std::string(text.data(), text.size());
}

std::string to_lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return text;
}

// "name" or "name:port", where port is digits only.
bool is_loopback_authority(const std::string &authority)
{
    std::string       host = to_lower(authority);
    const std::size_t colon = host.rfind(':');
    if (colon != std::string::npos) {
        const std::string port = host.substr(colon + 1);
        if (port.empty() || !std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
            return false;
        host.resize(colon);
    }
    return host == "127.0.0.1" || host == "localhost";
}

// Accepts only http(s) origins on the loopback host. A browser sends Origin
// with cross-site requests; other MCP clients normally send none.
bool is_allowed_origin(const std::string &origin)
{
    const std::string lower = to_lower(origin);
    for (const char *scheme : {"http://", "https://"}) {
        const std::size_t length = std::char_traits<char>::length(scheme);
        if (lower.compare(0, length, scheme) == 0) {
            const std::string authority = lower.substr(length);
            return authority.find('/') == std::string::npos && is_loopback_authority(authority);
        }
    }
    return false;
}

// Compares without stopping at the first difference.
bool equal_constant_time(const std::string &a, const std::string &b)
{
    unsigned char difference = a.size() == b.size() ? 0 : 1;
    const std::size_t count  = a.size() > b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < count; ++i) {
        const unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        difference |= static_cast<unsigned char>(ca ^ cb);
    }
    return difference == 0;
}

bool is_authorized(const std::string &header, const std::string &token)
{
    static const std::string scheme = "bearer ";
    if (token.empty() || header.size() <= scheme.size() || to_lower(header.substr(0, scheme.size())) != scheme)
        return false;
    return equal_constant_time(header.substr(scheme.size()), token);
}

HttpReply plain_reply(unsigned status, const std::string &text)
{
    HttpReply reply;
    reply.status       = status;
    reply.content_type = "text/plain; charset=utf-8";
    reply.body         = text;
    return reply;
}

HttpReply json_reply(unsigned status, const json &value)
{
    HttpReply reply;
    reply.status       = status;
    reply.content_type = "application/json";
    reply.body         = dump_json(value);
    return reply;
}

} // namespace

HttpReply handle_http_request(const HttpRequestView &request, const std::string &token, const Protocol &protocol)
{
    // 1. The request must be addressed to the loopback host. This stops a web
    //    page from reaching the server through a DNS name it controls.
    if (!is_loopback_authority(request.host))
        return plain_reply(403, "Forbidden: unexpected Host header.\n");

    // 2. A browser on another site must not be able to call the server.
    if (request.has_origin && !is_allowed_origin(request.origin))
        return plain_reply(403, "Forbidden: origin not allowed.\n");

    // 3. One endpoint. The query string is ignored on purpose: the token is
    //    never accepted from the URL.
    if (request.target.substr(0, request.target.find('?')) != Server::EndpointPath)
        return plain_reply(404, "Not found.\n");

    // 4. Every request carries the token.
    if (!is_authorized(request.authorization, token)) {
        HttpReply reply        = plain_reply(401, "Unauthorized: send \"Authorization: Bearer <token>\".\n");
        reply.www_authenticate = true;
        return reply;
    }

    // 5. Requests are sent with POST. This server opens no event stream.
    if (request.method != "POST") {
        HttpReply reply = plain_reply(405, "Method not allowed: use POST.\n");
        reply.allow     = "POST";
        return reply;
    }

    if (to_lower(request.content_type).compare(0, 16, "application/json") != 0)
        return plain_reply(415, "Unsupported media type: send application/json.\n");

    if (request.has_protocol_version && !Protocol::is_supported_version(request.protocol_version))
        return plain_reply(400, "Bad request: unsupported MCP-Protocol-Version.\n");

    const json message = json::parse(request.body, nullptr, false);
    if (message.is_discarded())
        return json_reply(400, Protocol::make_error(nullptr, Protocol::ErrorParse, "The request body is not valid JSON."));
    if (message.is_array())
        return json_reply(400, Protocol::make_error(nullptr, Protocol::ErrorInvalidRequest, "Batches are not supported: send one message per request."));

    const std::optional<json> response = protocol.handle(message);
    if (!response) {
        HttpReply reply;
        reply.status = 202;
        return reply;
    }
    return json_reply(200, *response);
}

namespace {

class Session : public std::enable_shared_from_this<Session>
{
public:
    Session(tcp::socket socket, const Protocol &protocol, const std::string &token, const std::atomic<bool> &running)
        : m_stream(std::move(socket)), m_protocol(protocol), m_token(token), m_running(running)
    {}

    void run() { read_request(); }

private:
    void read_request()
    {
        m_parser.emplace();
        m_parser->body_limit(MaxBodyBytes);
        m_stream.expires_after(ReadTimeout);
        auto self = shared_from_this();
        http::async_read(m_stream, m_buffer, *m_parser, [self](beast::error_code ec, std::size_t) { self->on_read(ec); });
    }

    void on_read(beast::error_code ec)
    {
        if (ec == http::error::body_limit) {
            write_reply(plain_reply(413, "Payload too large.\n"), false);
            return;
        }
        if (ec || !m_running.load()) {
            close_socket();
            return;
        }

        const auto &request = m_parser->get();

        HttpRequestView view;
        view.method        = to_string(request.method_string());
        view.target        = to_string(request.target());
        view.host          = to_string(request[http::field::host]);
        view.has_origin    = request.find(http::field::origin) != request.end();
        view.origin        = to_string(request[http::field::origin]);
        view.authorization = to_string(request[http::field::authorization]);
        view.content_type  = to_string(request[http::field::content_type]);
        if (auto it = request.find("MCP-Protocol-Version"); it != request.end()) {
            view.has_protocol_version = true;
            view.protocol_version     = to_string(it->value());
        }
        view.body = request.body();

        const bool keep_alive = request.keep_alive();

        // A tool may take a while: no deadline while it runs.
        m_stream.expires_never();
        write_reply(handle_http_request(view, m_token, m_protocol), keep_alive);
    }

    void write_reply(const HttpReply &reply, bool keep_alive)
    {
        auto response = std::make_shared<http::response<http::string_body>>(http::int_to_status(reply.status), 11);
        response->set(http::field::cache_control, "no-store");
        response->set("X-Content-Type-Options", "nosniff");
        if (!reply.content_type.empty())
            response->set(http::field::content_type, reply.content_type);
        if (!reply.allow.empty())
            response->set(http::field::allow, reply.allow);
        if (reply.www_authenticate)
            response->set(http::field::www_authenticate, "Bearer");
        response->keep_alive(keep_alive);
        response->body() = reply.body;
        response->prepare_payload();

        m_stream.expires_after(WriteTimeout);
        auto self = shared_from_this();
        http::async_write(m_stream, *response, [self, response, keep_alive](beast::error_code ec, std::size_t) {
            if (ec || !keep_alive || !self->m_running.load()) {
                self->close_socket();
                return;
            }
            self->read_request();
        });
    }

    void close_socket()
    {
        beast::error_code ignored;
        m_stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
        m_stream.socket().close(ignored);
    }

    beast::tcp_stream                                         m_stream;
    beast::flat_buffer                                        m_buffer;
    std::optional<http::request_parser<http::string_body>>    m_parser;
    const Protocol &                                          m_protocol;
    const std::string &                                       m_token;
    const std::atomic<bool> &                                 m_running;
};

} // namespace

struct Server::Runtime
{
    asio::io_context  io{1};
    tcp::acceptor     acceptor{io};
    std::thread       worker;
    std::atomic<bool> running{false};
    std::string       token;
    unsigned short    port{0};

    void accept_next(const Protocol &protocol)
    {
        acceptor.async_accept([this, &protocol](beast::error_code ec, tcp::socket socket) {
            if (!running.load())
                return;
            if (!ec) {
                beast::error_code endpoint_error;
                const tcp::endpoint peer = socket.remote_endpoint(endpoint_error);
                if (!endpoint_error && peer.address().is_loopback())
                    std::make_shared<Session>(std::move(socket), protocol, token, running)->run();
            }
            accept_next(protocol);
        });
    }
};

Server::Server(const Protocol &protocol, LogFn log) : m_protocol(protocol), m_log(std::move(log)) {}

Server::~Server()
{
    stop();
}

bool Server::start(const ServerConfig &config, std::string &error)
{
    if (m_runtime) {
        error = "The MCP server is already running.";
        return false;
    }
    if (config.token.empty()) {
        error = "The MCP server needs an access token.";
        return false;
    }

    auto runtime   = std::make_unique<Runtime>();
    runtime->token = config.token;

    const tcp::endpoint endpoint(asio::ip::make_address_v4("127.0.0.1"), config.port);
    beast::error_code   ec;
    runtime->acceptor.open(endpoint.protocol(), ec);
#ifndef _WIN32
    // On Windows this option would let another process take over the port.
    if (!ec)
        runtime->acceptor.set_option(asio::socket_base::reuse_address(true), ec);
#endif
    if (!ec)
        runtime->acceptor.bind(endpoint, ec);
    if (!ec)
        runtime->acceptor.listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
        error = "Cannot listen on 127.0.0.1:" + std::to_string(config.port) + ": " + ec.message();
        return false;
    }

    const tcp::endpoint bound = runtime->acceptor.local_endpoint(ec);
    if (ec || !bound.address().is_loopback()) {
        error = "The MCP server refuses to listen on a non-loopback address.";
        return false;
    }
    runtime->port = bound.port();
    runtime->running.store(true);
    runtime->accept_next(m_protocol);

    Runtime *raw    = runtime.get();
    runtime->worker = std::thread([raw] { raw->io.run(); });
    m_runtime       = std::move(runtime);

    if (m_log)
        m_log("listening on 127.0.0.1:" + std::to_string(m_runtime->port));
    return true;
}

void Server::stop()
{
    if (!m_runtime)
        return;
    m_runtime->running.store(false);
    beast::error_code ignored;
    m_runtime->acceptor.close(ignored);
    m_runtime->io.stop();
    if (m_runtime->worker.joinable())
        m_runtime->worker.join();
    m_runtime.reset();
    if (m_log)
        m_log("stopped");
}

bool Server::is_running() const
{
    return m_runtime != nullptr;
}

unsigned short Server::port() const
{
    return m_runtime ? m_runtime->port : 0;
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
