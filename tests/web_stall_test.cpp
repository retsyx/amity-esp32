/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// The HTTPS deadline guard, components/web/stall.cpp, built whole. The core
// fakes supply its timer on the scripted clock and a task per thread; HTTPD's
// private request state is built here. The test stands in for the SDK
// functions the linker routes through the guard, and native socket pairs show
// when an expiry shuts a session's socket down.
#include "stall.hpp"
#include "web_stall.h"
#include "core_fakes.hpp"
#include "esp_httpd_priv.h"
#include "esp_timer.h"
#include "scenario_main.hpp"
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
esp_err_t __wrap_httpd_sess_new(httpd_data *server, int socket);
esp_err_t __wrap_httpd_sess_process(httpd_data *server, sock_db *session);
esp_err_t __wrap_httpd_sess_close_lru(httpd_data *server);
esp_err_t __real_httpd_sess_new(httpd_data *server, int socket);
esp_err_t __real_httpd_sess_process(httpd_data *server, sock_db *session);
esp_err_t __real_httpd_sess_close_lru(httpd_data *server);
esp_err_t __wrap_httpd_req_new(httpd_data *server, sock_db *session);
esp_err_t __wrap_httpd_uri(httpd_data *server);
esp_err_t __wrap_httpd_req_delete(httpd_data *server);
esp_err_t __real_httpd_req_new(httpd_data *server, sock_db *session);
esp_err_t __real_httpd_uri(httpd_data *server);
esp_err_t __real_httpd_req_delete(httpd_data *server);
}

namespace {

using web::stall::handshake_us;
using web::stall::head_us;
using web::stall::transfer_us;

// Transfers of known size get time at the minimum rate on top of the base:
// the 68 KB UI script about 9.2 s, a 2.5 MB unread upload about 161 s.
static_assert(transfer_us(0) == 5000000 && transfer_us(16384) == 6000000);
static_assert(transfer_us(68696) == 9192871 && transfer_us(2554212) == 160896728);

struct Pair {
    int fds[2];
    Pair() { CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0); }
    ~Pair() {
        close(fds[0]);
        close(fds[1]);
    }
    // The server's blocked receive ends once its socket is shut down.
    bool ended() {
        char byte;
        return recv(fds[0], &byte, 1, MSG_DONTWAIT) == 0;
    }
};

// An HTTPD server with its current request and that request's session.
struct Server {
    httpd_data data{};
    sock_db session{};
    Server() {
        data.hd_req.handle = &data;
        data.hd_req.aux = &data.hd_req_aux;
        data.hd_req_aux.sd = &session;
        session.handle = &data;
        session.fd = -1;
    }
    httpd_req_t *request() { return &data.hd_req; }
};

Server secure_server, homekit_server, other_server;
httpd_data *guarded = &secure_server.data;  // the server the SDK stand-ins expect deadlines for
std::string events;
bool fail_head = false, expire_head = false, expire_purge = false;
int head_socket = -1;
esp_err_t started = ESP_OK, stopped = ESP_OK;
std::function<void()> head_work, handler_work;

// The guard's timer for the HTTPS server, or for HomeKit's.
amity_fake::Timer timer(const std::string &name = "https_stall") {
    std::vector<amity_fake::Timer> found;
    for (const auto &each : amity_fake::timers())
        if (each.name == name) found.push_back(each);
    CHECK(found.size() == 1);
    return found.front();
}
bool armed(const std::string &name = "https_stall") {
    for (const auto &each : amity_fake::timers())
        if (each.name == name && each.armed) return true;
    return false;
}
bool homekit_armed() { return armed("homekit_stall"); }
bool armed_for(uint64_t timeout_us) {
    const auto current = timer();
    return current.armed && current.deadline_us == amity_fake::now_us() + int64_t(timeout_us);
}
// The esp_timer task runs an armed timer's callback at expiry.
void expire_now() {
    if (armed()) amity_fake::advance_us(timer().deadline_us - amity_fake::now_us());
}

void prepare_and_serve() {
    CHECK(web::stall::prepare() == ESP_OK);
    web::stall::serve(&secure_server.data);
}

}  // namespace

// The SDK accepts a connection, opening its session if it has a function for
// that, and later handles the session's requests.
esp_err_t __real_httpd_sess_new(httpd_data *server, int) {
    events += server->config.open_fn ? "new-open," : "new,";
    return ESP_OK;
}
esp_err_t __real_httpd_sess_process(httpd_data *, sock_db *) {
    events += "process,";
    return ESP_OK;
}
esp_err_t __real_httpd_sess_close_lru(httpd_data *) {
    events += "close-queued,";
    return ESP_OK;
}
esp_err_t httpd_sess_close_lru_direct(httpd_data *) {
    events += "close,";
    return ESP_OK;
}
esp_err_t httpd_sess_update_lru_counter(httpd_handle_t, int) {
    events += "used,";
    return ESP_OK;
}
// HomeKit's server.
esp_err_t httpd_start(httpd_handle_t *handle, const httpd_config_t *config) {
    CHECK(timer("homekit_stall").starts == 0);
    events += config->open_fn ? "start-open," : "start,";
    *handle = &homekit_server.data;
    return started;
}
esp_err_t httpd_stop(httpd_handle_t handle) {
    CHECK(handle == &homekit_server.data);
    events += "stop,";
    return stopped;
}
// The SDK parses a head, routes it, then runs the handler.
esp_err_t __real_httpd_uri(httpd_data *server) {
    // Handlers run without the head deadline.
    CHECK(server == &homekit_server.data ? !homekit_armed() : !armed());
    CHECK(server == &secure_server.data || server == &homekit_server.data || server == &other_server.data);
    events += "handler,";
    if (handler_work) handler_work();
    return ESP_OK;
}
esp_err_t __real_httpd_req_new(httpd_data *server, sock_db *session) {
    if (server == guarded)
        CHECK(armed_for(head_us) && session->fd == head_socket);
    else if (server != &homekit_server.data)
        CHECK(!armed());
    events += "head,";
    if (head_work) std::exchange(head_work, nullptr)();
    if (fail_head) return ESP_FAIL;
    if (expire_head) {
        expire_now();
        return ESP_FAIL;
    }
    return __wrap_httpd_uri(server);
}
esp_err_t __real_httpd_req_delete(httpd_data *server) {
    const bool purge = server == guarded && server->hd_req_aux.remaining_len;
    CHECK(armed() == purge);
    if (purge) CHECK(armed_for(transfer_us(server->hd_req_aux.remaining_len)));
    events += purge ? "purge," : "delete,";
    if (expire_purge) {
        expire_now();
        return ESP_FAIL;
    }
    return ESP_OK;
}

namespace {

// Phases before the timer exists are unguarded rather than failing; a
// failed timer creation is reported, and the timer is created once.
void before_prepare() {
    web::stall::arm(3, 1);
    web::stall::disarm();
    CHECK(amity_fake::timers().empty());
    amity_fake::fail_timer_creations(1);
    CHECK(web::stall::prepare() == ESP_ERR_NO_MEM);
    CHECK(amity_fake::timers().empty());
    CHECK(web::stall::prepare() == ESP_OK);
    CHECK(web::stall::prepare() == ESP_OK);
    CHECK(amity_fake::timers().size() == 1 && !timer().armed && timer().period_us == 0);
}

void request_head() {
    // A request head gets 5 s from its first byte.
    CHECK(head_us == 5000000);
    prepare_and_serve();
    // A complete head is routed before the handler, and nothing stays armed.
    Pair pair;
    head_socket = pair.fds[0];
    sock_db session{};
    session.fd = pair.fds[0];
    CHECK(__wrap_httpd_req_new(&secure_server.data, &session) == ESP_OK && events == "head,handler,");
    CHECK(!armed() && !pair.ended());
    // A head that fails before it is routed ends its deadline too.
    events.clear();
    fail_head = true;
    CHECK(__wrap_httpd_req_new(&secure_server.data, &session) == ESP_FAIL && events == "head,");
    CHECK(!armed() && !pair.ended());
    fail_head = false;
    // A head still incomplete at its deadline ends the blocked receive.
    events.clear();
    expire_head = true;
    CHECK(__wrap_httpd_req_new(&secure_server.data, &session) == ESP_FAIL && events == "head,");
    CHECK(pair.ended() && !armed());
    CHECK(timer().starts == 3);
}

void unread_body() {
    prepare_and_serve();
    // Only an unread body is purged under a deadline.
    Pair pair;
    secure_server.session.fd = pair.fds[0];
    secure_server.data.hd_req_aux.remaining_len = 0;
    CHECK(__wrap_httpd_req_delete(&secure_server.data) == ESP_OK);
    secure_server.data.hd_req_aux.remaining_len = 4096;
    CHECK(__wrap_httpd_req_delete(&secure_server.data) == ESP_OK);
    CHECK(events == "delete,purge," && !armed() && !pair.ended());
    // A purge still running at its deadline ends the blocked receive.
    expire_purge = true;
    CHECK(__wrap_httpd_req_delete(&secure_server.data) == ESP_FAIL);
    CHECK(pair.ended() && !armed());
}

void handler_response() {
    prepare_and_serve();
    // A handler's response gets its size allowance, on the server task only.
    Pair pair;
    head_socket = pair.fds[0];
    sock_db session{};
    session.fd = pair.fds[0];
    secure_server.session.fd = pair.fds[0];
    bool responded = false;
    handler_work = [&] {
        // Only the HTTPS server's own responses are bounded.
        {
            web::stall::Response other(other_server.request(), 68696);
            CHECK(!armed());
        }
        {
            web::stall::Response bound(secure_server.request(), 68696);
            CHECK(armed_for(transfer_us(68696)));
            // A response streamed from another task, as logs are, is not bounded.
            std::thread([] { web::stall::Response streamed(secure_server.request(), 1); }).join();
            CHECK(armed_for(transfer_us(68696)));
        }
        CHECK(!armed() && !pair.ended());
        // A client that stops reading is cut off at the deadline.
        {
            web::stall::Response bound(secure_server.request(), 10);
            CHECK(armed_for(transfer_us(10)));
            expire_now();
            CHECK(pair.ended());
        }
        CHECK(!armed());
        responded = true;
    };
    CHECK(__wrap_httpd_req_new(&secure_server.data, &session) == ESP_OK && responded && events == "head,handler,");
    handler_work = nullptr;
    // Outside a handler, nothing is bounded.
    {
        web::stall::Response bound(secure_server.request(), 10);
        CHECK(!armed());
    }
}

void other_server_passes() {
    prepare_and_serve();
    // Another HTTPD server passes through unchanged.
    Pair pair;
    sock_db session{};
    session.fd = pair.fds[0];
    other_server.session.fd = pair.fds[0];
    other_server.data.hd_req_aux.remaining_len = 4096;
    handler_work = [] {
        web::stall::Response bound(other_server.request(), 68696);
        CHECK(!armed());
    };
    CHECK(__wrap_httpd_req_new(&other_server.data, &session) == ESP_OK);
    CHECK(__wrap_httpd_req_delete(&other_server.data) == ESP_OK);
    CHECK(events == "head,handler,delete," && !pair.ended());
    handler_work = nullptr;
    // Releasing another server keeps the HTTPS server guarded; releasing the
    // HTTPS server stops guarding it.
    web::stall::release(&other_server.data);
    head_socket = pair.fds[0];
    events.clear();
    CHECK(__wrap_httpd_req_new(&secure_server.data, &session) == ESP_OK && events == "head,handler,");
    web::stall::release(&secure_server.data);
    guarded = nullptr;
    secure_server.session.fd = pair.fds[0];
    secure_server.data.hd_req_aux.remaining_len = 4096;
    events.clear();
    CHECK(__wrap_httpd_req_new(&secure_server.data, &session) == ESP_OK);
    CHECK(__wrap_httpd_req_delete(&secure_server.data) == ESP_OK);
    CHECK(events == "head,handler,delete," && !pair.ended());
}

// HomeKit's server starts with a deadline of its own.
void homekit_start() {
    httpd_config_t config{};
    config.open_fn = [](httpd_handle_t, int) { return ESP_OK; };
    httpd_handle_t server = nullptr;
    amity_fake::fail_timer_creations(1);
    CHECK(web_stall_start_homekit(&server, &config) == ESP_ERR_NO_MEM && events.empty());
    // A server that did not start is not bounded, and may start later.
    sock_db session{};
    started = ESP_FAIL;
    CHECK(web_stall_start_homekit(&server, &config) == ESP_FAIL && events == "start-open,");
    head_work = [] { CHECK(!homekit_armed()); };
    CHECK(__wrap_httpd_req_new(&homekit_server.data, &session) == ESP_OK && !head_work);
    started = ESP_OK;
    events.clear();
    CHECK(web_stall_start_homekit(&server, &config) == ESP_OK && server == &homekit_server.data);
    CHECK(events == "start-open," && amity_fake::timers().size() == 1);
    // It is bounded until it has stopped.
    const auto bounded = [&] {
        bool result = false;
        head_work = [&] { result = homekit_armed(); };
        CHECK(__wrap_httpd_req_new(&homekit_server.data, &session) == ESP_OK);
        return result;
    };
    stopped = ESP_FAIL;
    CHECK(web_stall_stop_homekit(server) == ESP_FAIL && bounded());
    stopped = ESP_OK;
    CHECK(web_stall_stop_homekit(server) == ESP_OK && !bounded());
}

// The two servers run on different tasks, so one's requests never touch the
// other's deadline. Only the request heads of HomeKit's server are bounded.
void homekit_requests() {
    httpd_handle_t server = nullptr;
    const httpd_config_t config{};
    CHECK(web_stall_start_homekit(&server, &config) == ESP_OK);
    prepare_and_serve();
    // While one server waits for a head, another begins on the other server.
    // Only the first one's deadline passes.
    const auto overlap = [](Server &first, Server &second) {
        Pair late, timely;
        sock_db late_session{}, timely_session{};
        late_session.fd = late.fds[0];
        timely_session.fd = timely.fds[0];
        head_socket = (&first == &secure_server ? late : timely).fds[0];
        head_work = [&] {
            amity_fake::advance_ms(1000);
            head_work = [&] {
                amity_fake::advance_us(int64_t(head_us) - 1000001);
                CHECK(armed() && homekit_armed() && !late.ended());
                amity_fake::advance_us(1);
                CHECK(armed() != homekit_armed() && late.ended());
            };
            CHECK(__wrap_httpd_req_new(&second.data, &timely_session) == ESP_OK);
            fail_head = true;
        };
        CHECK(__wrap_httpd_req_new(&first.data, &late_session) == ESP_FAIL);
        fail_head = false;
        CHECK(!armed() && !homekit_armed() && !timely.ended());
    };
    overlap(homekit_server, secure_server);
    overlap(secure_server, homekit_server);
    // Its handlers, unread bodies and sessions pass through.
    handler_work = [] {
        web::stall::Response bound(homekit_server.request(), 68696);
        CHECK(!armed() && !homekit_armed());
    };
    events.clear();
    sock_db session{};
    homekit_server.data.hd_req_aux.remaining_len = 4096;
    CHECK(__wrap_httpd_req_new(&homekit_server.data, &session) == ESP_OK);
    CHECK(__wrap_httpd_req_delete(&homekit_server.data) == ESP_OK && !homekit_armed());
    homekit_server.data.config.open_fn = [](httpd_handle_t, int) { return ESP_OK; };
    CHECK(__wrap_httpd_sess_new(&homekit_server.data, 7) == ESP_OK);
    CHECK(__wrap_httpd_sess_process(&homekit_server.data, &homekit_server.session) == ESP_OK);
    CHECK(__wrap_httpd_sess_close_lru(&homekit_server.data) == ESP_OK);
    CHECK(events == "head,handler,delete,new-open,process,close-queued,");
}

// The HTTPS server opens a session once it has something to read;
// web_silent_connection_test.cpp runs this on the SDK's server. Another
// server's session opens as its connection is accepted.
void session_opening() {
    prepare_and_serve();
    static esp_err_t opened;
    const httpd_open_func_t open = [](httpd_handle_t, int) {
        events += "open,";
        return opened;
    };
    int transport;
    secure_server.data.config.open_fn = other_server.data.config.open_fn = open;
    CHECK(__wrap_httpd_sess_new(&secure_server.data, 7) == ESP_OK && events == "new,used,");
    CHECK(secure_server.data.config.open_fn == open);
    events.clear();
    opened = ESP_FAIL;
    CHECK(__wrap_httpd_sess_process(&secure_server.data, &secure_server.session) == ESP_FAIL && events == "open,");
    events.clear();
    opened = ESP_OK;
    CHECK(__wrap_httpd_sess_process(&secure_server.data, &secure_server.session) == ESP_OK && events == "open,used,");
    events.clear();
    secure_server.session.transport_ctx = &transport;
    CHECK(__wrap_httpd_sess_process(&secure_server.data, &secure_server.session) == ESP_OK && events == "process,");
    events.clear();
    CHECK(__wrap_httpd_sess_close_lru(&secure_server.data) == ESP_OK && events == "close,");
    events.clear();
    CHECK(__wrap_httpd_sess_new(&other_server.data, 7) == ESP_OK);
    CHECK(__wrap_httpd_sess_process(&other_server.data, &other_server.session) == ESP_OK);
    CHECK(__wrap_httpd_sess_close_lru(&other_server.data) == ESP_OK);
    CHECK(events == "new-open,process,close-queued,");
}

// The handshake deadline uses the same timer for the session's socket.
void handshake() {
    // A TLS handshake gets 5 s.
    CHECK(handshake_us == 5000000);
    prepare_and_serve();
    Pair pair;
    web::stall::arm(pair.fds[0], handshake_us);
    CHECK(armed_for(handshake_us));
    expire_now();
    CHECK(pair.ended());
    web::stall::disarm();
    CHECK(!armed());
    // Expiry after a disarm cannot reach a reused descriptor.
    Pair reused;
    expire_now();
    CHECK(!reused.ended());
}

}  // namespace

int main(int argc, char **argv) {
    return amity_test::run(argc, argv,
                           {{"before-prepare", before_prepare},
                            {"request-head", request_head},
                            {"unread-body", unread_body},
                            {"handler-response", handler_response},
                            {"other-server", other_server_passes},
                            {"homekit-start", homekit_start},
                            {"homekit-requests", homekit_requests},
                            {"session-opening", session_opening},
                            {"handshake", handshake}});
}
