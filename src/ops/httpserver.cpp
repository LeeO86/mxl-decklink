// SPDX-License-Identifier: MIT
#include "httpserver.hpp"

#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "util/logging.hpp"
#include "util/threading.hpp"

namespace mxldl::ops
{
    namespace
    {
        // Connections served at the same time (one thread each); more get 503 at once.
        constexpr int kMaxConnections = 32;

        char const* statusText(int status)
        {
            switch (status)
            {
                case 200: return "OK";
                case 404: return "Not Found";
                case 405: return "Method Not Allowed";
                case 503: return "Service Unavailable";
                default: return "Unknown";
            }
        }
    }

    HttpServer::HttpServer(int port, HttpHandler handler, std::string name)
        : _port(port)
        , _handler(std::move(handler))
        , _name(std::move(name))
    {}

    HttpServer::~HttpServer()
    {
        stop();
    }

    void HttpServer::start()
    {
        _listenFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (_listenFd < 0)
        {
            throw std::runtime_error("socket() failed: " + std::string(std::strerror(errno)));
        }
        int const one = 1;
        ::setsockopt(_listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(_port));
        if (::bind(_listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        {
            ::close(_listenFd);
            _listenFd = -1;
            throw std::runtime_error("bind(" + std::to_string(_port) + ") failed: " + std::string(std::strerror(errno)));
        }
        if (::listen(_listenFd, SOMAXCONN) != 0)
        {
            ::close(_listenFd);
            _listenFd = -1;
            throw std::runtime_error("listen() failed: " + std::string(std::strerror(errno)));
        }

        _running.store(true);
        _thread = std::thread([this] {
            util::setThreadName(_name);
            acceptLoop();
        });
        log::info("http_server_started", {{"name", _name}, {"port", _port}});
    }

    void HttpServer::stop()
    {
        if (!_running.exchange(false))
        {
            return;
        }
        if (_listenFd >= 0)
        {
            ::shutdown(_listenFd, SHUT_RDWR);
            ::close(_listenFd);
            _listenFd = -1;
        }
        if (_thread.joinable())
        {
            _thread.join();
        }
        // Connection threads end within the read and send timeouts; they use this object.
        for (int i = 0; i < 100 && _active.load() > 0; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    void HttpServer::acceptLoop()
    {
        while (_running.load())
        {
            pollfd pfd{_listenFd, POLLIN, 0};
            int const rc = ::poll(&pfd, 1, 250);
            if (rc <= 0)
            {
                continue;
            }
            int const fd = ::accept4(_listenFd, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0)
            {
                // Without a free file descriptor poll() returns at once again.
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            // Each connection on its own thread: before, one at a time, so a client that sent
            // nothing held every request for the read timeout, and one that read its reply slowly
            // held them with no limit. When all are taken, the one that has waited longest for its
            // request makes room, so clients that send nothing cannot take /livez away.
            if (_active.load() >= kMaxConnections && dropOldestWaiting())
            {
                for (int i = 0; i < 100 && _active.load() >= kMaxConnections; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            if (_active.load() >= kMaxConnections)
            {
                static constexpr char kBusy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                ::send(fd, kBusy, sizeof(kBusy) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
                ::close(fd);
                continue;
            }
            ++_active;
            {
                std::lock_guard const lock{_waitingMu};
                _waiting.push_back(fd);
            }
            std::thread([this, fd] {
                handleConnection(fd);
                stopWaiting(fd);
                ::close(fd);
                --_active;
            }).detach();
        }
    }

    bool HttpServer::dropOldestWaiting()
    {
        std::lock_guard const lock{_waitingMu};
        if (_waiting.empty())
        {
            return false;
        }
        ::shutdown(_waiting.front(), SHUT_RDWR); // its thread wakes up and closes it
        _waiting.erase(_waiting.begin());
        return true;
    }

    void HttpServer::stopWaiting(int fd)
    {
        std::lock_guard const lock{_waitingMu};
        std::erase(_waiting, fd);
    }

    std::optional<std::string> HttpRequest::queryParam(std::string const& name) const
    {
        std::size_t pos = 0;
        while (pos < query.size())
        {
            std::size_t end = query.find('&', pos);
            if (end == std::string::npos)
            {
                end = query.size();
            }
            std::string const pair = query.substr(pos, end - pos);
            std::size_t const eq = pair.find('=');
            std::string const key = eq == std::string::npos ? pair : pair.substr(0, eq);
            if (key == name)
            {
                std::string raw = eq == std::string::npos ? "" : pair.substr(eq + 1);
                // Percent decoding (+ = space).
                std::string out;
                out.reserve(raw.size());
                for (std::size_t i = 0; i < raw.size(); ++i)
                {
                    if (raw[i] == '+')
                    {
                        out += ' ';
                    }
                    else if (raw[i] == '%' && i + 2 < raw.size())
                    {
                        auto const hex = raw.substr(i + 1, 2);
                        out += static_cast<char>(std::strtol(hex.c_str(), nullptr, 16));
                        i += 2;
                    }
                    else
                    {
                        out += raw[i];
                    }
                }
                return out;
            }
            pos = end + 1;
        }
        return std::nullopt;
    }

    void HttpServer::handleConnection(int fd)
    {
        // Read the request head + body (bounded, with a small timeout); a reply that the client does
        // not take within the send timeout is dropped.
        timeval tv{};
        tv.tv_sec = 3;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        timeval sendTv{};
        sendTv.tv_sec = 2;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTv, sizeof(sendTv));

        constexpr std::size_t kMaxRequest = 1 << 20; // config PUTs stay small
        std::string request;
        char buf[4096];
        std::size_t headerEnd = std::string::npos;
        std::size_t contentLength = 0;
        while (request.size() < kMaxRequest)
        {
            if (headerEnd != std::string::npos && request.size() >= headerEnd + 4 + contentLength)
            {
                break;
            }
            ssize_t const n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0)
            {
                break;
            }
            request.append(buf, static_cast<std::size_t>(n));
            if (headerEnd == std::string::npos)
            {
                headerEnd = request.find("\r\n\r\n");
                if (headerEnd != std::string::npos)
                {
                    // Parse Content-Length from the header block.
                    std::string headers = request.substr(0, headerEnd);
                    for (auto& c : headers)
                    {
                        c = static_cast<char>(::tolower(c));
                    }
                    if (auto const p = headers.find("content-length:"); p != std::string::npos)
                    {
                        contentLength = static_cast<std::size_t>(::strtoul(headers.c_str() + p + 15, nullptr, 10));
                        if (contentLength > kMaxRequest)
                        {
                            break;
                        }
                    }
                }
            }
        }

        stopWaiting(fd);

        HttpResponse resp;
        std::size_t const lineEnd = request.find("\r\n");
        std::string const requestLine = lineEnd == std::string::npos ? request : request.substr(0, lineEnd);
        std::size_t const sp1 = requestLine.find(' ');
        std::size_t const sp2 = requestLine.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos || headerEnd == std::string::npos)
        {
            // Malformed request line / missing header terminator — not a missing route.
            std::string const errOut = "HTTP/1.1 400 Bad Request\r\nContent-Length: 12\r\nConnection: close\r\n\r\nbad request\n";
            ::send(fd, errOut.data(), errOut.size(), MSG_NOSIGNAL);
            return;
        }

        HttpRequest req;
        req.method = requestLine.substr(0, sp1);
        req.path = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);
        if (auto const q = req.path.find('?'); q != std::string::npos)
        {
            req.query = req.path.substr(q + 1);
            req.path.resize(q);
        }
        if (request.size() >= headerEnd + 4)
        {
            req.body = request.substr(headerEnd + 4, contentLength);
        }

        if (req.method != "GET" && req.method != "HEAD" && req.method != "POST" && req.method != "PUT")
        {
            resp = {405, "text/plain; charset=utf-8", "method not allowed\n"};
        }
        else
        {
            {
                std::unique_lock lock{_handlerMu, std::defer_lock}; // only the handler; reading and sending run unlocked
                if (req.path != "/livez")
                {
                    lock.lock(); // the others may wait for a channel that starts or stops
                }
                resp = _handler(req);
            }
            if (req.method == "HEAD")
            {
                resp.body.clear();
            }
        }

        std::string out = "HTTP/1.1 " + std::to_string(resp.status) + " " + statusText(resp.status) +
                          "\r\n"
                          "Content-Type: " +
                          resp.contentType +
                          "\r\n"
                          "Content-Length: " +
                          std::to_string(resp.body.size()) +
                          "\r\n"
                          "Connection: close\r\n"
                          "\r\n" +
                          resp.body;
        std::size_t sent = 0;
        while (sent < out.size())
        {
            ssize_t const n = ::send(fd, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);
            if (n <= 0)
            {
                break;
            }
            sent += static_cast<std::size_t>(n);
        }
    }
}
