#include "http_server.hpp"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <utility>

#if defined(_WIN32)
using Socket = SOCKET;
inline constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using Socket = int;
inline constexpr Socket kInvalidSocket = -1;
#endif

namespace
{

constexpr std::size_t kMaxHeaderSize = 64 * 1024; // 64 KiB
constexpr int kListenBacklog = 16;

std::string to_lower(std::string_view value)
{
    std::string lowered(value);
    for (char& c : lowered)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return lowered;
}

std::string_view trim(std::string_view value)
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
    {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
    {
        value.remove_suffix(1);
    }
    return value;
}

std::string last_error_string()
{
#if defined(_WIN32)
    return "WSA error " + std::to_string(WSAGetLastError());
#else
    return std::strerror(errno);
#endif
}

void close_socket(Socket socket)
{
    if (socket == kInvalidSocket)
    {
        return;
    }
#if defined(_WIN32)
    ::closesocket(socket);
#else
    ::close(socket);
#endif
}

void shutdown_write(Socket socket)
{
    if (socket == kInvalidSocket)
    {
        return;
    }
#if defined(_WIN32)
    ::shutdown(socket, SD_SEND);
#else
    ::shutdown(socket, SHUT_WR);
#endif
}

bool send_all(Socket socket, std::string_view data)
{
    std::size_t sent = 0;
    while (sent < data.size())
    {
        auto const remaining = data.size() - sent;
        int const n = ::send(socket, data.data() + sent,
                             remaining < 0x7fffffff ? static_cast<int>(remaining) : 0x7fffffff, 0);
        if (n > 0)
        {
            sent += static_cast<std::size_t>(n);
        }
        else if (n == 0)
        {
            return sent == data.size();
        }
        else
        {
#if !defined(_WIN32)
            if (errno == EINTR)
            {
                continue;
            }
#endif
            return false;
        }
    }
    return true;
}

std::string_view reason_phrase(int status)
{
    switch (status)
    {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Content Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default: return "Status";
    }
}

// --- Winsock lifetime: WSAStartup/WSACleanup once per live server,
// reference-counted so overlapping servers stay balanced. -----------
#if defined(_WIN32)
std::mutex& wsa_mutex()
{
    static std::mutex mutex;
    return mutex;
}

int& wsa_ref_count()
{
    static int count = 0;
    return count;
}

void wsa_acquire()
{
    std::lock_guard<std::mutex> lock(wsa_mutex());
    if (wsa_ref_count() == 0)
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        {
            throw std::runtime_error("WSAStartup failed");
        }
    }
    ++wsa_ref_count();
}

void wsa_release()
{
    std::lock_guard<std::mutex> lock(wsa_mutex());
    if (--wsa_ref_count() == 0)
    {
        WSACleanup();
    }
    if (wsa_ref_count() < 0)
    {
        wsa_ref_count() = 0;
    }
}
#endif

void send_response(Socket socket, HttpResponse const& response)
{
    std::string out;
    out += "HTTP/1.1 ";
    out += std::to_string(response.status);
    out += ' ';
    out += reason_phrase(response.status);
    out += "\r\n";
    // Server / Connection / Content-Length are always (re)written
    // below, so drop handler copies of them (any case) to avoid dupes.
    for (auto const& [key, value] : response.headers)
    {
        auto const lower = to_lower(key);
        if (lower == "server" || lower == "connection" || lower == "content-length")
        {
            continue;
        }
        out += key;
        out += ": ";
        out += value;
        out += "\r\n";
    }
    out += "Server: transmission-lt\r\n";
    out += "Connection: close\r\n";
    out += "Content-Length: ";
    out += std::to_string(response.body.size());
    out += "\r\n";
    out += "\r\n";
    out += response.body;
    send_all(socket, out);
}

// Returns {offset, length} of the header terminator, or {-1, 0}.
// Accepts both "\r\n\r\n" and a bare "\n\n".
std::pair<std::size_t, std::size_t> find_header_terminator(std::string_view buffer)
{
    if (auto const pos = buffer.find("\r\n\r\n"); pos != std::string_view::npos)
    {
        return {pos, 4};
    }
    if (auto const pos = buffer.find("\n\n"); pos != std::string_view::npos)
    {
        return {pos, 2};
    }
    return {std::string_view::npos, 0};
}

// Read until the header terminator. Returns false on EOF/error; if
// the header block exceeds the cap, returns false with too_large set.
bool read_header_block(Socket socket, std::string& header_text, std::string& leftover, bool& too_large)
{
    too_large = false;
    std::string buffer;
    char chunk[4096];
    while (true)
    {
        if (auto const [pos, length] = find_header_terminator(buffer); pos != std::string_view::npos)
        {
            header_text = buffer.substr(0, pos);
            if (pos + length < buffer.size())
            {
                leftover = buffer.substr(pos + length);
            }
            return true;
        }
        if (buffer.size() > kMaxHeaderSize)
        {
            too_large = true;
            return false;
        }
        int const n = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
        if (n > 0)
        {
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        else if (n == 0)
        {
            return false; // client went away before finishing the headers
        }
        else
        {
#if !defined(_WIN32)
            if (errno == EINTR)
            {
                continue;
            }
#endif
            return false;
        }
    }
}

bool parse_content_length(std::string_view value, std::size_t& out)
{
    if (value.empty())
    {
        return false;
    }
    std::size_t parsed = 0;
    for (char const c : value)
    {
        if (c < '0' || c > '9')
        {
            return false;
        }
        auto const digit = static_cast<std::size_t>(c - '0');
        if (parsed > (static_cast<std::size_t>(-1) - digit) / 10)
        {
            return false;
        }
        parsed = parsed * 10 + digit;
    }
    out = parsed;
    return true;
}

// Split header_text into lines (stripping a trailing '\r'), parse
// the request line and the headers into `out`. False => 400.
bool parse_request_headers(std::string_view header_text, HttpRequest& out)
{
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start <= header_text.size())
    {
        auto const newline = header_text.find('\n', start);
        std::string_view line = header_text.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        if (newline == std::string_view::npos)
        {
            break;
        }
        start = newline + 1;
    }
    if (lines.empty() || lines.front().empty())
    {
        return false;
    }

    // Request line: exactly "METHOD SP target SP HTTP/1.x".
    std::vector<std::string_view> parts;
    std::size_t part_start = 0;
    while (part_start <= lines.front().size())
    {
        auto const space = lines.front().find(' ', part_start);
        parts.push_back(lines.front().substr(part_start, space - part_start));
        if (space == std::string_view::npos)
        {
            break;
        }
        part_start = space + 1;
    }
    if (parts.size() != 3 || parts[0].empty() || parts[1].empty()
        || (parts[2] != "HTTP/1.0" && parts[2] != "HTTP/1.1"))
    {
        return false;
    }
    out.method = std::string(parts[0]);
    auto const query = parts[1].find('?');
    std::string_view path = parts[1].substr(0, query);
    if (path.empty())
    {
        return false;
    }
    out.path = std::string(path);

    for (std::size_t i = 1; i < lines.size(); ++i)
    {
        if (lines[i].empty())
        {
            continue;
        }
        auto const colon = lines[i].find(':');
        if (colon == std::string_view::npos)
        {
            return false;
        }
        auto const name = trim(lines[i].substr(0, colon));
        if (name.empty())
        {
            return false;
        }
        // Duplicate header names: last one wins.
        out.headers[to_lower(name)] = std::string(trim(lines[i].substr(colon + 1)));
    }
    return true;
}

void read_body(Socket socket, std::string& leftover, std::size_t content_length, std::string& body)
{
    body = leftover.substr(0, leftover.size() < content_length ? leftover.size() : content_length);
    char chunk[4096];
    while (body.size() < content_length)
    {
        auto const remaining = content_length - body.size();
        auto const want = static_cast<int>(remaining < sizeof(chunk) ? remaining : sizeof(chunk));
        int const n = ::recv(socket, chunk, want, 0);
        if (n > 0)
        {
            body.append(chunk, static_cast<std::size_t>(n));
        }
        else if (n == 0)
        {
            break; // premature EOF: hand the handler what arrived
        }
        else
        {
#if !defined(_WIN32)
            if (errno == EINTR)
            {
                continue;
            }
#endif
            break;
        }
    }
}

} // namespace

HttpResponse HttpResponse::json(nlohmann::json const& doc, int status)
{
    HttpResponse response;
    response.status = status;
    response.headers["Content-Type"] = "application/json";
    response.body = doc.dump();
    return response;
}

HttpServer::HttpServer(int port, std::string bind_address, Handler handler,
                       std::uint32_t socket_mode)
    : port_(port)
    , bind_address_(std::move(bind_address))
    , socket_mode_(socket_mode)
    , handler_(std::move(handler))
{
    if (port < 0 || port > 65535)
    {
        throw std::invalid_argument("port out of range: " + std::to_string(port));
    }
}

HttpServer::~HttpServer()
{
    try
    {
        stop();
    }
    catch (...)
    {
    }
}

void HttpServer::start()
{
    if (running_.load())
    {
        return;
    }

#if defined(_WIN32)
    wsa_acquire();
#endif

#if defined(_WIN32)
    Socket socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    Socket socket = ::socket(use_unix_socket() ? AF_UNIX : AF_INET, SOCK_STREAM,
                             use_unix_socket() ? 0 : IPPROTO_TCP);
#endif
    if (socket == kInvalidSocket)
    {
#if defined(_WIN32)
        wsa_release();
#endif
        throw std::runtime_error("socket() failed: " + last_error_string());
    }

    try
    {
#if !defined(_WIN32)
        if (use_unix_socket())
        {
            // AF_UNIX: clear any stale socket file from a previous
            // run first (bind() would fail on it), then bind,
            // listen and set the configured permission bits.
            ::unlink(bind_address_.c_str());
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            if (bind_address_.size() >= sizeof(address.sun_path))
            {
                throw std::runtime_error("unix socket path too long: " + bind_address_);
            }
            std::strncpy(address.sun_path, bind_address_.c_str(), sizeof(address.sun_path) - 1);
            if (::bind(socket, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) != 0)
            {
                throw std::runtime_error("bind() failed: " + last_error_string());
            }
            if (::listen(socket, kListenBacklog) != 0)
            {
                throw std::runtime_error("listen() failed: " + last_error_string());
            }
            if (::chmod(bind_address_.c_str(), static_cast<mode_t>(socket_mode_ & 07777)) != 0)
            {
                throw std::runtime_error("chmod() failed: " + last_error_string());
            }
            actual_port_ = 0; // no TCP port in unix-socket mode
        }
        else
#endif
        {
            int const reuse = 1;
            if (::setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char const*>(&reuse), sizeof(reuse)) != 0)
            {
                throw std::runtime_error("setsockopt(SO_REUSEADDR) failed: " + last_error_string());
            }

            std::string const bind_address = bind_address_.empty() ? "0.0.0.0" : bind_address_;
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<std::uint16_t>(port_));
            if (::inet_pton(AF_INET, bind_address.c_str(), &address.sin_addr) != 1)
            {
                throw std::runtime_error("invalid bind address: " + bind_address);
            }
            if (::bind(socket, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) != 0)
            {
                throw std::runtime_error("bind() failed: " + last_error_string());
            }
            if (::listen(socket, kListenBacklog) != 0)
            {
                throw std::runtime_error("listen() failed: " + last_error_string());
            }

            sockaddr_in bound{};
            socklen_t bound_length = sizeof(bound);
            if (::getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &bound_length) != 0)
            {
                throw std::runtime_error("getsockname() failed: " + last_error_string());
            }
            actual_port_ = ntohs(bound.sin_port);
        }
    }
    catch (...)
    {
        close_socket(socket);
#if !defined(_WIN32)
        if (use_unix_socket())
        {
            ::unlink(bind_address_.c_str());
        }
#endif
#if defined(_WIN32)
        wsa_release();
#endif
        throw;
    }

    listen_socket_ = socket;
    running_.store(true);
    try
    {
        accept_thread_ = std::thread([this, socket, handler = handler_]
                                    { accept_loop(socket, handler); });
    }
    catch (...)
    {
        running_.store(false);
        close_socket(socket);
#if !defined(_WIN32)
        if (use_unix_socket())
        {
            ::unlink(bind_address_.c_str());
        }
#endif
        listen_socket_ = kInvalidSocket;
        actual_port_ = 0;
#if defined(_WIN32)
        wsa_release();
#endif
        throw;
    }
}

bool HttpServer::use_unix_socket() const
{
#if defined(_WIN32)
    return false; // '/' paths stay TCP (and fail inet_pton) on Windows
#else
    return !bind_address_.empty() && bind_address_.front() == '/';
#endif
}

void HttpServer::stop()
{
    if (!running_.exchange(false))
    {
        return;
    }

    Socket const socket = listen_socket_;
    if (socket != kInvalidSocket)
    {
        // shutdown() wakes a blocked accept() on POSIX; on Windows it
        // does not reliably do so once a connection has been accepted,
        // so also close the socket before joining the accept thread.
        // The accept thread keeps its own copy of the socket value.
#if defined(_WIN32)
        ::shutdown(socket, SD_BOTH);
#else
        ::shutdown(socket, SHUT_RDWR);
#endif
        close_socket(socket);
        listen_socket_ = kInvalidSocket;
    }
    if (accept_thread_.joinable())
    {
        if (accept_thread_.get_id() == std::this_thread::get_id())
        {
            accept_thread_.detach(); // called from the accept thread: do not self-join
        }
        else
        {
            accept_thread_.join();
        }
    }

    std::vector<Worker> workers;
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        workers.swap(workers_);
    }
    for (auto& worker : workers)
    {
        if (!worker.thread.joinable())
        {
            continue;
        }
        if (worker.thread.get_id() == std::this_thread::get_id())
        {
            // The handler runs in a worker thread and session-set
            // calls stop() from inside it: joining ourselves would
            // std::terminate. Detach instead -- the thread finishes
            // (send_response + close) and exits on its own, and a
            // joinable std::thread left in `workers` would terminate
            // in the vector's destructor.
            worker.thread.detach();
        }
        else
        {
            worker.thread.join();
        }
    }

#if !defined(_WIN32)
    if (use_unix_socket())
    {
        // Remove the socket file once the listen socket is closed
        // and every worker has finished.
        ::unlink(bind_address_.c_str());
    }
#endif
#if defined(_WIN32)
    wsa_release();
#endif
    actual_port_ = 0;
}

int HttpServer::actual_port() const
{
    return actual_port_;
}

bool HttpServer::running() const
{
    return running_.load();
}

void HttpServer::accept_loop(Socket listen_socket, Handler handler)
{
    while (running_.load())
    {
        sockaddr_storage peer{};
        socklen_t peer_len = sizeof(peer);
        Socket const client = ::accept(listen_socket, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (client == kInvalidSocket)
        {
            if (!running_.load())
            {
                break;
            }
#if !defined(_WIN32)
            if (errno == EINTR)
            {
                continue;
            }
#endif
            continue;
        }
        std::string remote_address;
        char address_text[INET6_ADDRSTRLEN]{};
        void const* address_bytes = nullptr;
        if (peer.ss_family == AF_INET)
        {
            address_bytes = &reinterpret_cast<sockaddr_in const&>(peer).sin_addr;
        }
        else if (peer.ss_family == AF_INET6)
        {
            address_bytes = &reinterpret_cast<sockaddr_in6 const&>(peer).sin6_addr;
        }
        if (address_bytes != nullptr
            && ::inet_ntop(peer.ss_family, address_bytes, address_text, sizeof(address_text)) != nullptr)
        {
            remote_address = address_text;
        }
        // Bound each read: a client that connects and holds the socket
        // open must not stall stop() (which joins every worker) for
        // the whole systemd TimeoutStopSec.
#if defined(_WIN32)
        DWORD const rcv_timeout_ms = 10'000;
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<char const*>(&rcv_timeout_ms), sizeof(rcv_timeout_ms));
#else
        timeval rcv_timeout{};
        rcv_timeout.tv_sec = 10;
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &rcv_timeout, sizeof(rcv_timeout));
#endif
        try
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            // Reap workers that already finished: join() on a done
            // thread returns at once, and dropping the entry keeps
            // workers_ bounded by in-flight connections, not total.
            for (auto it = workers_.begin(); it != workers_.end();)
            {
                if (it->done->load() && it->thread.joinable())
                {
                    it->thread.join();
                    it = workers_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            auto done = std::make_shared<std::atomic<bool>>(false);
            Worker worker;
            worker.done = done;
            worker.thread = std::thread([this, client, handler, remote_address, done] {
                handle_connection(client, handler, remote_address);
                done->store(true);
            });
            workers_.push_back(std::move(worker));
        }
        catch (...)
        {
            close_socket(client);
        }
    }
}

void HttpServer::handle_connection(Socket client, Handler handler, std::string const& remote_address)
{
    try
    {
        std::string header_text;
        std::string leftover;
        bool too_large = false;
        if (!read_header_block(client, header_text, leftover, too_large))
        {
            if (too_large)
            {
                send_response(client, HttpResponse::json(nlohmann::json{{"result", "Bad Request"}}, 400));
            }
        }
        else
        {
            HttpRequest request;
            request.remote_address = remote_address;
            if (!parse_request_headers(header_text, request))
            {
                send_response(client, HttpResponse::json(nlohmann::json{{"result", "Bad Request"}}, 400));
            }
            else
            {
                std::size_t content_length = 0;
                bool length_ok = true;
                if (auto const it = request.headers.find("content-length"); it != request.headers.end())
                {
                    length_ok = parse_content_length(it->second, content_length);
                }
                if (!length_ok)
                {
                    send_response(client, HttpResponse::json(nlohmann::json{{"result", "Bad Request"}}, 400));
                }
                else
                {
                    read_body(client, leftover, content_length, request.body);
                    HttpResponse response;
                    try
                    {
                        if (!handler)
                        {
                            response = HttpResponse::json(nlohmann::json{{"result", "Internal Server Error"}}, 500);
                        }
                        else
                        {
                            response = handler(request);
                        }
                    }
                    catch (...)
                    {
                        response = HttpResponse::json(nlohmann::json{{"result", "Internal Server Error"}}, 500);
                    }
                    send_response(client, response);
                }
            }
        }
    }
    catch (...)
    {
        // A send error (client already gone) etc. -- just close below.
    }
    shutdown_write(client);
    close_socket(client);
}
