// SPDX-License-Identifier: MIT
// Minimal HTTP/1.1 server for health and metrics endpoints (SPECIFICATION.md
// §7.1). Control-plane only; hand-rolled to avoid runtime dependencies.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mxldl::ops
{
    struct HttpResponse
    {
        int status = 200;
        std::string contentType = "text/plain; charset=utf-8";
        std::string body;
    };

    struct HttpRequest
    {
        std::string method; // GET/HEAD/POST/PUT
        std::string path; // without query string
        std::string query; // raw query string (no leading '?')
        std::string body;

        /// Returns the (percent-decoded) value of one query parameter.
        [[nodiscard]] std::optional<std::string> queryParam(std::string const& name) const;
    };

    using HttpHandler = std::function<HttpResponse(HttpRequest const&)>;

    class HttpServer
    {
    public:
        HttpServer(int port, HttpHandler handler, std::string name);
        ~HttpServer();

        HttpServer(HttpServer const&) = delete;
        HttpServer& operator=(HttpServer const&) = delete;

        /// Binds and starts the accept loop. Throws std::runtime_error on
        /// bind failure.
        void start();
        void stop();

        [[nodiscard]] int port() const
        {
            return _port;
        }

    private:
        void acceptLoop();
        void handleConnection(int fd);
        /// Ends the connection that has waited longest for its request; false when none waits.
        bool dropOldestWaiting();
        void stopWaiting(int fd);

        int _port;
        HttpHandler _handler;
        std::string _name;
        int _listenFd = -1;
        std::atomic<bool> _running{false};
        std::thread _thread;
        std::atomic<int> _active{0}; // connections being served right now (one thread each)
        std::mutex _waitingMu;
        std::vector<int> _waiting; // connections whose request is not complete yet, oldest first
        std::mutex _handlerMu; // the handler runs one request at a time; /livez beside them
    };
}
