// SPDX-License-Identifier: MIT
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <doctest/doctest.h>

#include "ops/httpserver.hpp"

using namespace mxldl::ops;

namespace
{
    int connectTo(int port)
    {
        int const fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        timeval const tv{5, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<std::uint16_t>(port));
        REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        return fd;
    }

    std::string get(int port)
    {
        int const fd = connectTo(port);
        std::string const req = "GET /livez HTTP/1.1\r\n\r\n";
        ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
        std::string reply;
        char buf[256];
        for (ssize_t n = 0; (n = ::recv(fd, buf, sizeof(buf), 0)) > 0;)
        {
            reply.append(buf, static_cast<std::size_t>(n));
        }
        ::close(fd);
        return reply;
    }
}

TEST_CASE("connections that send nothing do not take the web server away")
{
    // A free port, found the usual way.
    std::unique_ptr<HttpServer> server;
    int port = 0;
    for (port = 49100; port < 49200; ++port)
    {
        try
        {
            server = std::make_unique<HttpServer>(port, [](HttpRequest const&) { return HttpResponse{200, "text/plain", "ok"}; }, "test-http");
            server->start();
            break;
        }
        catch (std::runtime_error const&)
        {
            server.reset();
        }
    }
    REQUIRE(server);

    std::vector<int> idle;
    for (int i = 0; i < 100; ++i)
    {
        idle.push_back(connectTo(port));
    }
    for (int i = 0; i < 5; ++i)
    {
        auto const start = std::chrono::steady_clock::now();
        CHECK(get(port).find("200 OK") != std::string::npos);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    }
    for (int const fd : idle)
    {
        ::close(fd);
    }
    CHECK(get(port).find("200 OK") != std::string::npos);
}
