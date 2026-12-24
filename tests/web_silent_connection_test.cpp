/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// The HTTPS server beside connections that send nothing: Amity's server
// configuration and deadline guard over the pinned SDK's whole HTTP server, on
// loopback TCP. A hello each way stands in for TLS. As in the SDK, the server
// waits for the client's whole hello on its only task.
#include "stall.hpp"
#include "tls_identity.hpp"
#include "web.hpp"
#include "core_fakes.hpp"
#include "esp_https_server.h"
#include "scenario_main.hpp"
#include "seams.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
int __wrap_esp_tls_server_session_create(esp_tls_cfg_server_t *cfg, int socket, esp_tls_t *tls);
int __real_esp_tls_server_session_create(esp_tls_cfg_server_t *cfg, int socket, esp_tls_t *tls);
}

namespace {

const std::string client_hello = "client hello", server_hello = "server hello";
constexpr auto patience = std::chrono::seconds(10);
// The connections the server keeps, from web.cpp.
std::size_t places = 0;
std::atomic<unsigned> handshakes{0};
uint16_t port = 0;

uint16_t free_port(int type) {
    const int fd = socket(AF_INET, type, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    CHECK(fd >= 0 && !bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) &&
          !getsockname(fd, reinterpret_cast<sockaddr *>(&address), &size));
    close(fd);
    return ntohs(address.sin_port);
}

// The SDK's httpd_ssl_open.
esp_err_t open_session(httpd_handle_t server, int socket) {
    esp_tls_cfg_server_t config{};
    if (__wrap_esp_tls_server_session_create(&config, socket, nullptr)) return ESP_FAIL;
    httpd_sess_set_transport_ctx(server, socket, std::malloc(1), std::free);
    return ESP_OK;
}

}  // namespace

int __real_esp_tls_server_session_create(esp_tls_cfg_server_t *, int socket, esp_tls_t *) {
    ++handshakes;
    std::string hello(client_hello.size(), '\0');
    if (recv(socket, hello.data(), hello.size(), MSG_WAITALL) != ssize_t(hello.size()) || hello != client_hello)
        return -1;
    return send(socket, server_hello.data(), server_hello.size(), 0) == ssize_t(server_hello.size()) ? 0 : -1;
}
esp_err_t web::tls_identity(const std::string &, std::string &, std::string &) { return ESP_OK; }
esp_err_t httpd_ssl_start(httpd_handle_t *handle, httpd_ssl_config_t *config) {
    config->httpd.open_fn = open_session;
    places = config->httpd.max_open_sockets;
    // Another process may take a free port before the server does.
    for (int tries = 1;; ++tries) {
        config->httpd.server_port = port = free_port(SOCK_STREAM);
        config->httpd.ctrl_port = free_port(SOCK_DGRAM);
        const auto result = httpd_start(handle, &config->httpd);
        if (result == ESP_OK || tries == 10) return result;
    }
}
esp_err_t httpd_ssl_stop(httpd_handle_t handle) { return httpd_stop(handle); }

namespace {

class Connection {
public:
    Connection() : fd_(socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in server{};
        server.sin_family = AF_INET;
        server.sin_port = htons(port);
        server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(fd_ >= 0 && connect(fd_, reinterpret_cast<sockaddr *>(&server), sizeof(server)) == 0);
    }
    Connection(const Connection &) = delete;
    ~Connection() { close(fd_); }

    // A send to a connection the server closed shows when reading the answer.
    void send_all(const std::string &text) { send(fd_, text.data(), text.size(), 0); }
    // Whether the server closes the connection within the time.
    bool closed(std::chrono::milliseconds wait = patience) const {
        pollfd ready{fd_, POLLIN, 0};
        if (poll(&ready, 1, int(wait.count())) == 0) return false;
        char byte;
        return recv(fd_, &byte, 1, MSG_PEEK) <= 0;
    }
    // Whether exactly this text comes from the server in time.
    bool receives(const std::string &text) {
        std::string received;
        while (received.size() < text.size()) {
            pollfd ready{fd_, POLLIN, 0};
            char byte;
            if (poll(&ready, 1, int(std::chrono::milliseconds(patience).count())) != 1 || recv(fd_, &byte, 1, 0) != 1)
                return false;
            received += byte;
        }
        return received == text;
    }
    bool greet() {
        send_all(client_hello);
        return receives(server_hello);
    }
    bool page() {
        send_all("GET /page HTTP/1.1\r\nHost: amity\r\n\r\n");
        return receives("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 4\r\n\r\npage");
    }

private:
    int fd_;
};
using Connections = std::vector<std::unique_ptr<Connection>>;

Connections open(std::size_t count) {
    Connections connections;
    while (connections.size() < count) connections.push_back(std::make_unique<Connection>());
    return connections;
}

class Server {
public:
    Server() {
        signal(SIGPIPE, SIG_IGN);
        amity_fake::waits(amity_fake::Waits::block);
        amity_seam::install<&web::credentials_init>([](const std::string &) { return ESP_OK; });
        CHECK(web::start(handle_, "amity", "") == ESP_OK);
        CHECK(web::route(handle_, "/page", HTTP_GET, [](httpd_req_t *request) {
            return httpd_resp_send(request, "page", HTTPD_RESP_USE_STRLEN);
        }) == ESP_OK);
        task_ = amity_fake::start_task(amity_fake::tasks().back().handle);
    }
    ~Server() {
        CHECK(web::stop(handle_) == ESP_OK);
        task_.join();
    }

private:
    httpd_handle_t handle_ = nullptr;
    std::thread task_;
};

// The handshake deadline runs once the server waits for the rest of a hello.
void expire_handshake() {
    const auto armed = [] {
        const auto timers = amity_fake::timers();
        return timers.size() == 1 && timers.front().armed;
    };
    const auto deadline = std::chrono::steady_clock::now() + patience;
    while (!armed()) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    amity_fake::advance_us(int64_t(web::stall::handshake_us));
}

// However many connections stay silent, a page that is open keeps its
// connection and new connections are served. None of it waits for a deadline,
// since the clock stands still.
void opened_in_turn() {
    Server server;
    Connection browser;
    CHECK(browser.greet() && browser.page());
    Connections silent;
    for (std::size_t i = 0; i < 3 * places; ++i) {
        silent.push_back(std::make_unique<Connection>());
        CHECK(browser.page());
        Connection other;
        CHECK(other.greet() && other.page());
    }
    // Only the connections that spoke cost a handshake.
    CHECK(handshakes == 1 + 3 * places);
}

// A browser's spare connection, or a first message that was lost on the way,
// is served whenever its first message comes.
void late_hello() {
    Server server;
    Connection spare, browser;
    CHECK(browser.greet() && browser.page());
    amity_fake::advance_ms(60000);
    CHECK(spare.greet() && spare.page() && browser.page());
}

// With every place taken by silent connections, the connections a browser
// opens together replace the ones that have waited longest, not each other.
void opened_together() {
    Server server;
    auto silent = open(places);
    auto browser = open(places - 1);
    for (std::size_t i = 0; i < browser.size(); ++i) CHECK(silent[i]->closed());
    for (auto &connection : browser) connection->send_all(client_hello);
    for (auto &connection : browser) CHECK(connection->receives(server_hello) && connection->page());
    CHECK(!silent.back()->closed(std::chrono::milliseconds(0)));
}

// A connection that greets late is in use from then on, so the next new
// connection takes the place of another one.
void late_hello_in_use() {
    Server server;
    Connection spare;
    auto others = open(places - 1);
    for (auto &connection : others) CHECK(connection->greet() && connection->page());
    CHECK(spare.greet());
    Connection next;
    CHECK(next.greet() && next.page() && others.front()->closed());
    CHECK(spare.page());
}

// A hello that stops halfway holds the server until its deadline, which
// counts from its first byte, and then loses its connection.
void partial_hello() {
    Server server;
    Connection partial;
    amity_fake::advance_ms(60000);
    partial.send_all(client_hello.substr(0, 1));
    expire_handshake();
    CHECK(partial.closed());
    Connection browser;
    CHECK(browser.greet() && browser.page());
}

// A wrong hello and a client that leaves without one each end their own
// connection only.
void failed_handshakes() {
    Server server;
    Connection browser;
    CHECK(browser.greet() && browser.page());
    for (std::size_t i = 0; i < places; ++i) {
        Connection wrong;
        wrong.send_all(std::string(client_hello.size(), '?'));
        CHECK(wrong.closed());
        { Connection leaves; }
        CHECK(browser.page());
    }
}

}  // namespace

int main(int argc, char **argv) {
    return amity_test::run(argc, argv,
                           {{"opened-in-turn", opened_in_turn},
                            {"late-hello", late_hello},
                            {"opened-together", opened_together},
                            {"late-hello-in-use", late_hello_in_use},
                            {"partial-hello", partial_hello},
                            {"failed-handshakes", failed_handshakes}});
}
