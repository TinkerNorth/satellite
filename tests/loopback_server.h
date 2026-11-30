// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "httplib.h"

#include <thread>

namespace satellite::test {

// A route table on a loopback port, served for as long as the fixture lives.
// Register the routes on `server`, then start().
class LoopbackServer {
  public:
    LoopbackServer() = default;
    LoopbackServer(const LoopbackServer&) = delete;
    LoopbackServer& operator=(const LoopbackServer&) = delete;
    ~LoopbackServer() {
        server.stop();
        if (thread_.joinable()) thread_.join();
    }

    // False when no loopback port could be bound.
    bool start() {
        port_ = server.bind_to_any_port("127.0.0.1");
        if (port_ <= 0) return false;
        thread_ = std::thread(serve, &server);
        server.wait_until_ready();
        return true;
    }

    int port() const { return port_; }

    httplib::Client client() const {
        httplib::Client cli("127.0.0.1", port_);
        cli.set_connection_timeout(5);
        cli.set_read_timeout(5);
        return cli;
    }

    httplib::Server server;

  private:
    static void serve(httplib::Server* s) { s->listen_after_bind(); }

    int port_ = 0;
    std::thread thread_;
};

} // namespace satellite::test
