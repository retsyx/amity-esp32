/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// The HomeKit connection limit: the pinned SDK's whole HTTP server, the fork's
// server setup, Pair Verify, sessions, pairings and encrypted transport, with
// as many places as sdkconfig.defaults configures, over loopback TCP. The
// cryptography is replaced by copies; homekit_crypto_test.py checks the real
// key derivation.
extern "C" {
#include "amity_hap.h"
#include "esp_hap_keystore.h"
#include "esp_hap_main.h"
#include "esp_mfi_rand.h"
#include "hap_platform_memory.h"
#include "hexdump.h"
#include "hkdf-sha.h"
#include "homekit_connections_sdk.h"
#include "sodium/crypto_aead_chacha20poly1305.h"
#include "sodium/crypto_scalarmult_curve25519.h"
#include "sodium/crypto_sign_ed25519.h"
int hap_mdns_announce(bool first);
int hap_mdns_deannounce(void);
int hap_mdns_deannounce_for_rename(void);
int hap_ip_services_stop(void);
void hap_disable_all_char_notif(int index);
}
#include "core_fakes.hpp"
#include "scenario_main.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

uint16_t homekit_test_server_port, homekit_test_control_port;
hap_priv_t hap_priv;

namespace {
std::atomic<unsigned> notifications{0};
std::vector<std::string> disconnected;
// The accessories are sent in this many parts of 999 bytes. A connection that
// nobody reads can hold fewer.
int accessories_parts = 1024;
std::atomic<int> accessories_requests{0};
}

// Cryptography: ciphertext is plaintext, and every signature is valid.
int crypto_scalarmult_curve25519(unsigned char *q, const unsigned char *, const unsigned char *) {
    std::memset(q, 1, crypto_scalarmult_curve25519_BYTES);
    return 0;
}
int crypto_sign_ed25519_detached(unsigned char *sig, unsigned long long *, const unsigned char *, unsigned long long,
                                 const unsigned char *) {
    std::memset(sig, 2, crypto_sign_ed25519_BYTES);
    return 0;
}
int crypto_sign_ed25519_verify_detached(const unsigned char *, const unsigned char *, unsigned long long,
                                        const unsigned char *) { return 0; }
int crypto_aead_chacha20poly1305_ietf_encrypt_detached(unsigned char *c, unsigned char *mac, unsigned long long *,
        const unsigned char *m, unsigned long long mlen, const unsigned char *, unsigned long long,
        const unsigned char *, const unsigned char *, const unsigned char *) {
    std::memmove(c, m, mlen);
    std::memset(mac, 0, crypto_aead_chacha20poly1305_ietf_ABYTES);
    return 0;
}
int crypto_aead_chacha20poly1305_ietf_decrypt_detached(unsigned char *m, unsigned char *, const unsigned char *c,
        unsigned long long clen, const unsigned char *, const unsigned char *, unsigned long long,
        const unsigned char *, const unsigned char *) {
    std::memmove(m, c, clen);
    return 0;
}
int hkdf(SHAversion, const unsigned char *, int, const unsigned char *, int, const unsigned char *, int, uint8_t okm[],
         int okm_len) {
    std::memset(okm, 3, okm_len);
    return 0;
}
int esp_mfi_get_random(uint8_t *buf, uint16_t len) {
    std::memset(buf, 4, len);
    return len;
}

// The rest of the fork: memory, stored pairings, discovery and events.
void *hap_platform_memory_malloc(size_t size) { return std::malloc(size); }
void *hap_platform_memory_calloc(size_t count, size_t size) { return std::calloc(count, size); }
void hap_platform_memory_free(void *pointer) { std::free(pointer); }
void hex_dbg_with_name(char *, unsigned char *, int) {}
int hap_keystore_get(const char *, const char *, uint8_t *, size_t *) { return HAP_FAIL; }
int hap_keystore_set(const char *, const char *, const uint8_t *, size_t) { return HAP_SUCCESS; }
int hap_keystore_delete(const char *, const char *) { return HAP_SUCCESS; }
int hap_keystore_delete_namespace(const char *) { return HAP_SUCCESS; }
int hap_mdns_announce(bool) { return HAP_SUCCESS; }
int hap_mdns_deannounce(void) { return HAP_SUCCESS; }
int hap_mdns_deannounce_for_rename(void) { return HAP_SUCCESS; }
int hap_ip_services_stop(void) { return HAP_SUCCESS; }
int hap_send_event(hap_internal_event_t) { return HAP_SUCCESS; }
void hap_report_event(hap_event_t event, void *data, size_t) {
    if (event == HAP_EVENT_CTRL_DISCONNECTED) disconnected.push_back(static_cast<const char *>(data));
}
void hap_start_pairing_mode_timer(void) {}
void hap_disable_all_char_notif(int) {}
void hap_send_notification_unlocked(void *) { ++notifications; }
int hap_prepare_json_database(char *, int, void (*flush)(char *, void *), httpd_req_t *req) {
    std::string part(999, 'a');
    ++accessories_requests;
    for (int i = 0; i < accessories_parts; ++i) flush(part.data(), req);
    return HAP_SUCCESS;
}
hap_acc_t *hap_get_first_acc(void) {
    static __hap_acc_t accessory;
    accessory.identify_routine = [](hap_acc_t *) { return HAP_SUCCESS; };
    return reinterpret_cast<hap_acc_t *>(&accessory);
}

namespace {

// HomeKit requires eight connections.
constexpr int required = 8;
constexpr int places = CONFIG_HAP_HTTP_MAX_OPEN_SOCKETS;
// One place stays free for the connection that comes next.
constexpr int most = places - 1;
constexpr auto patience = std::chrono::seconds(10);

std::string tlv(uint8_t type, const std::string &value) {
    CHECK(value.size() < 255);
    return std::string{char(type), char(value.size())} + value;
}

std::string post(const std::string &path, const std::string &body) {
    return "POST " + path + " HTTP/1.1\r\nHost: amity\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\n\r\n" + body;
}
std::string pairings_request(uint8_t method, const std::string &rest = "") {
    return post("/pairings", tlv(kTLVType_State, "\x01") + tlv(kTLVType_Method, {char(method)}) + rest);
}

// A controller's or a stranger's connection.
class Connection {
public:
    // With a receive buffer size, no more than about that much is on its way.
    explicit Connection(int receive_buffer = 0) : fd_(socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in server{};
        server.sin_family = AF_INET;
        server.sin_port = htons(homekit_test_server_port);
        server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(fd_ >= 0);
        CHECK(!receive_buffer || !setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer)));
        CHECK(connect(fd_, reinterpret_cast<sockaddr *>(&server), sizeof(server)) == 0);
        const int on = 1;
        CHECK(!setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)));
        sockaddr_in local{};
        socklen_t size = sizeof(local);
        CHECK(!getsockname(fd_, reinterpret_cast<sockaddr *>(&local), &size));
        port_ = ntohs(local.sin_port);
    }
    Connection(const Connection &) = delete;
    ~Connection() { if (fd_ >= 0) close(fd_); }

    uint16_t port() const { return port_; }
    void leave() { close(fd_); fd_ = -1; }

    // Whether the server has closed the connection; waits for it to when asked.
    bool closed(std::chrono::milliseconds wait = std::chrono::milliseconds(0)) const {
        pollfd ready{fd_, POLLIN, 0};
        if (poll(&ready, 1, int(wait.count())) == 0) return false;
        char byte;
        return recv(fd_, &byte, 1, MSG_PEEK) <= 0;
    }

    // Whether something arrives within the time.
    bool answered(std::chrono::milliseconds wait) const {
        pollfd ready{fd_, POLLIN, 0};
        return poll(&ready, 1, int(wait.count())) == 1;
    }

    // The body of the response, or nothing once the server closed the connection.
    std::optional<std::string> request(const std::string &path, const std::string &body) {
        send_all(post(path, body));
        return response();
    }
    std::optional<std::string> response() {
        std::string text;
        while (true) {
            const auto head = text.find("\r\n\r\n");
            if (head != std::string::npos) {
                const auto length = text.find("Content-Length: ");
                CHECK(length < head);
                const size_t size = std::stoul(text.substr(length + 16));
                if (text.size() == head + 4 + size) return text.substr(head + 4);
            }
            const auto part = secure_ ? frame() : receive(1);
            if (!part) return std::nullopt;
            text += *part;
        }
    }

    // Reads until the server closes the encrypted connection. Whether that was
    // whole records, then at most the beginning of one.
    bool ends_within_a_record() {
        std::string bytes;
        while (const auto part = receive(1)) bytes += *part;
        size_t at = 0;
        while (at + 2 <= bytes.size()) {
            const size_t size = uint8_t(bytes[at]) | uint8_t(bytes[at + 1]) << 8;
            if (!size || size > 1024) return false;
            if (at + 2 + size + 16 > bytes.size()) break;
            if (bytes.substr(at + 2 + size, 16) != std::string(16, '\0')) return false;
            at += 2 + size + 16;
        }
        return at > 0;
    }

    // Pair Verify, after which the connection is encrypted.
    void begin_verify() {
        const auto reply = request("/pair-verify", tlv(kTLVType_State, "\x01") +
                                                       tlv(kTLVType_PublicKey, std::string(CURVE_KEY_LEN, 'k')));
        CHECK(reply && reply->substr(0, 3) == tlv(kTLVType_State, "\x02"));
    }
    void finish_verify(const std::string &controller) {
        const auto proof = tlv(kTLVType_Identifier, controller) + tlv(kTLVType_Signature, std::string(64, 's'));
        const auto reply = request("/pair-verify", tlv(kTLVType_State, "\x03") +
                                                       tlv(kTLVType_EncryptedData, proof + std::string(16, '\0')));
        CHECK(reply == tlv(kTLVType_State, "\x04"));
        secure_ = true;
    }
    void verify(const std::string &controller) { begin_verify(); finish_verify(controller); }

    std::optional<std::string> pairings(uint8_t method, const std::string &rest = "") {
        send_all(pairings_request(method, rest));
        return response();
    }
    // Uses the encrypted session.
    bool controls() {
        const auto reply = pairings(HAP_METHOD_LIST_PAIRINGS);
        return reply && reply->substr(0, 3) == tlv(kTLVType_State, "\x02");
    }

    void send_all(const std::string &text) { send_bytes(sealed(text)); }
    // The text as it goes over the network: one record once the connection is encrypted.
    std::string sealed(const std::string &text) const {
        if (!secure_) return text;
        CHECK(text.size() <= 1024);
        return std::string{char(text.size() & 0xff), char(text.size() >> 8)} + text + std::string(16, '\0');
    }
    void send_bytes(const std::string &bytes) {
        // A closed connection is found when reading the response.
        for (size_t sent = 0; sent < bytes.size();) {
#ifdef MSG_NOSIGNAL
            const auto count = send(fd_, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
#else
            const auto count = send(fd_, bytes.data() + sent, bytes.size() - sent, 0);
#endif
            if (count <= 0) return;
            sent += size_t(count);
        }
    }

private:
    std::optional<std::string> receive(size_t size) {
        std::string bytes(size, '\0');
        for (size_t received = 0; received < size;) {
            pollfd ready{fd_, POLLIN, 0};
            CHECK(poll(&ready, 1, int(std::chrono::milliseconds(patience).count())) == 1);
            const auto count = recv(fd_, bytes.data() + received, size - received, 0);
            if (count <= 0) return std::nullopt;
            received += size_t(count);
        }
        return bytes;
    }
    std::optional<std::string> frame() {
        const auto head = receive(2);
        if (!head) return std::nullopt;
        const size_t size = uint8_t((*head)[0]) | uint8_t((*head)[1]) << 8;
        const auto data = receive(size + 16);
        if (!data) return std::nullopt;
        return data->substr(0, size);
    }

    int fd_;
    uint16_t port_ = 0;
    bool secure_ = false;
};
using Connections = std::vector<std::unique_ptr<Connection>>;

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

using Handler = int (*)(httpd_req_t *);
Handler verify_handler = hap_http_pair_verify_handler, pairings_handler = hap_http_pairings_handler,
        accessories_handler = hap_http_get_accessories, identify_handler = hap_http_post_identify;
// Reads the body and takes the HAP lock, as hap_locked_request() does.
esp_err_t locked_request(httpd_req_t *req) {
    std::string bytes(req->content_len, '\0');
    for (size_t read = 0; read < bytes.size();) {
        const int count = httpd_req_recv(req, bytes.data() + read, bytes.size() - read);
        if (count <= 0) return ESP_FAIL;
        read += size_t(count);
    }
    hap_request_body_t body{bytes.data(), bytes.size(), 0};
    void *const context = req->user_ctx;
    req->user_ctx = &body;
    hap_amity_lock();
    const int result = (*static_cast<Handler *>(context))(req);
    hap_amity_unlock();
    req->user_ctx = context;
    return result;
}

std::atomic<int> identified{0};
std::function<void()> on_first_identify;
esp_err_t identify_request(httpd_req_t *req) {
    if (++identified == 1 && on_first_identify) on_first_identify();
    return locked_request(req);
}
const std::string already_paired = "{\"status\":-70401}";
// Several requests that arrive together, without waiting for the answers.
std::string identify_requests(int count, size_t padding = 0) {
    std::string text;
    for (int i = 0; i < count; ++i)
        text += "POST /identify HTTP/1.1\r\nHost: amity\r\n" +
                (padding ? "Padding: " + std::string(padding, 'x') + "\r\n" : "") + "\r\n";
    return text;
}

// The running HTTP server.
class Server {
public:
    Server() {
        signal(SIGPIPE, SIG_IGN);
        amity_fake::waits(amity_fake::Waits::block);
        amity_fake::advance_ms(1000);  // The server starts some time after boot.
        hap_priv.cfg.recv_timeout = hap_priv.cfg.send_timeout = 10;
        CHECK(hap_amity_init("amity") == HAP_SUCCESS);
        // Another process may take a free port before the server does.
        for (int tries = 1;; ++tries) {
            homekit_test_server_port = free_port(SOCK_STREAM);
            homekit_test_control_port = free_port(SOCK_DGRAM);
            if (hap_platform_httpd_start(&hap_priv.server) == ESP_OK) break;
            CHECK(tries < 10);
        }
        const httpd_uri_t verify{"/pair-verify", HTTP_POST, locked_request, &verify_handler};
        const httpd_uri_t pairings{"/pairings", HTTP_POST, locked_request, &pairings_handler};
        const httpd_uri_t accessories{"/accessories", HTTP_GET, locked_request, &accessories_handler};
        const httpd_uri_t identify{"/identify", HTTP_POST, identify_request, &identify_handler};
        CHECK(httpd_register_uri_handler(hap_priv.server, &verify) == ESP_OK &&
              httpd_register_uri_handler(hap_priv.server, &pairings) == ESP_OK &&
              httpd_register_uri_handler(hap_priv.server, &accessories) == ESP_OK &&
              httpd_register_uri_handler(hap_priv.server, &identify) == ESP_OK);
        task_ = amity_fake::start_task(amity_fake::tasks().back().handle);
    }
    ~Server() {
        CHECK(hap_platform_httpd_stop(&hap_priv.server) == ESP_OK);
        task_.join();
    }

    // The client port and the server's socket of each connection it holds.
    std::map<uint16_t, int> clients() {
        struct Snapshot {
            std::mutex mutex;
            std::condition_variable done;
            std::optional<std::map<uint16_t, int>> ports;
        } snapshot;
        const auto take = [](void *argument) {
            auto &result = *static_cast<Snapshot *>(argument);
            int sockets[places];
            size_t count = places;
            CHECK(httpd_get_client_list(hap_priv.server, &count, sockets) == ESP_OK);
            std::map<uint16_t, int> ports;
            for (size_t i = 0; i < count; ++i) {
                sockaddr_in peer{};
                socklen_t size = sizeof(peer);
                if (!getpeername(sockets[i], reinterpret_cast<sockaddr *>(&peer), &size))
                    ports.emplace(ntohs(peer.sin_port), sockets[i]);
            }
            const std::lock_guard lock(result.mutex);
            result.ports = std::move(ports);
            result.done.notify_one();
        };
        const auto deadline = std::chrono::steady_clock::now() + patience;
        while (httpd_queue_work(hap_priv.server, take, &snapshot) != ESP_OK) {
            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::unique_lock lock(snapshot.mutex);
        CHECK(snapshot.done.wait_for(lock, patience, [&] { return snapshot.ports.has_value(); }));
        return *snapshot.ports;
    }
    // Waits for the server to delete the connections it has shut down. It does
    // so after the queued call it handles next, so a second one comes later.
    void settle() {
        clients();
        clients();
    }
    // How many controllers' sessions exist.
    int sessions() {
        settle();
        hap_amity_lock();
        const int count = int(std::count_if(std::begin(hap_priv.sessions), std::end(hap_priv.sessions),
                                            [](const auto *session) { return session != nullptr; }));
        hap_amity_unlock();
        return count;
    }
    // Returns once the server holds the connection and has finished whatever
    // accepting it started.
    void wait_for(const Connection &connection) {
        const auto deadline = std::chrono::steady_clock::now() + patience;
        while (!clients().count(connection.port())) CHECK(std::chrono::steady_clock::now() < deadline);
        settle();
    }
    std::unique_ptr<Connection> open() {
        auto connection = std::make_unique<Connection>();
        wait_for(*connection);
        return connection;
    }
    std::unique_ptr<Connection> open(const std::string &controller) {
        auto connection = open();
        connection->verify(controller);
        return connection;
    }

private:
    std::thread task_;
};

void pair(int index, const std::string &id, bool admin = true) {
    auto &controller = hap_priv.controllers[index];
    controller.valid = true;
    controller.index = uint8_t(index);
    std::strcpy(controller.info.id, id.c_str());
    controller.info.perms = admin;
}
bool all_closed(const Connections &connections) {
    return std::all_of(connections.begin(), connections.end(),
                       [](const auto &connection) { return connection->closed(patience); });
}

// Eight paired controllers stay connected and in control however many
// connections that prove nothing are opened.
void idle_strangers() {
    Server server;
    pair(0, "phone");
    Connections controllers, strangers;
    for (int i = 0; i < required; ++i) controllers.push_back(server.open("phone"));
    for (int i = 0; i < 4 * places; ++i) strangers.push_back(server.open());
    for (const auto &controller : controllers) CHECK(!controller->closed() && controller->controls());
    CHECK(server.sessions() == required);
    CHECK(server.clients().size() == size_t(most));
    // Another controller still gets in, and a stranger makes room for it.
    const auto another = server.open("phone");
    CHECK(another->controls());
    for (const auto &controller : controllers) CHECK(!controller->closed() && controller->controls());
    CHECK(server.sessions() == required + 1);
}

// Of the connections without a proven pairing, the longest open one makes
// room, so a controller has the time to verify.
void oldest_stranger() {
    Server server;
    pair(0, "phone");
    Connections strangers;
    for (int i = 0; i < 3 * places; ++i) {
        strangers.push_back(server.open());
        const int gone = std::max(0, i + 1 - most);
        for (int j = 0; j <= i; ++j) CHECK(strangers[j]->closed() == (j < gone));
    }
    auto slow = server.open();
    slow->begin_verify();
    for (int i = 0; i < places - 2; ++i) strangers.push_back(server.open());
    slow->finish_verify("phone");
    CHECK(slow->controls());
    for (int i = 0; i < places; ++i) strangers.push_back(server.open());
    CHECK(slow->controls());
}

// The longest open one is known by when it connected, not by its place: a
// controller that took the place of an older connection has the time to verify.
void place_of_older() {
    Server server;
    pair(0, "phone");
    Connections strangers;
    for (int i = 0; i < most; ++i) strangers.push_back(server.open());
    strangers[0]->leave();
    server.settle();
    const auto controller = server.open();
    controller->begin_verify();
    strangers.push_back(server.open());
    for (size_t i = 1; i < strangers.size(); ++i) CHECK(strangers[i]->closed() == (i == 1));
    controller->finish_verify("phone");
    CHECK(controller->controls());
}

// A stranger that sent several requests together and was shut down before all
// were served leaves with the first answer that cannot be sent. Connections that
// wait meanwhile cost no controller its connection, and get in afterwards.
void pipelined_stranger() {
    Server server;
    pair(0, "phone");
    Connections controllers;
    for (int i = 0; i < required; ++i) controllers.push_back(server.open("phone"));
    const auto stranger = server.open();
    std::unique_ptr<Connection> next, last;
    on_first_identify = [&] {
        next = std::make_unique<Connection>();
        last = std::make_unique<Connection>();
    };
    stranger->send_all(identify_requests(4));
    CHECK(stranger->response() == already_paired);
    server.settle();
    server.wait_for(*last);
    CHECK(identified == 3);  // The third finds the server full.
    for (const auto &controller : controllers) CHECK(!controller->closed() && controller->controls());
    CHECK(server.sessions() == required && server.clients().size() == size_t(most));
}

// The quietest controller, once shut down, keeps its place until a request that
// it sent before is served. Connections that wait meanwhile cost no other
// controller its connection, and get in afterwards.
void pipelined_controller() {
    Server server;
    pair(0, "phone");
    accessories_parts = 1;
    Connections controllers;
    for (int i = 0; i <= required; ++i) controllers.push_back(server.open("phone"));
    const auto quietest = std::move(controllers.front());
    controllers.erase(controllers.begin());
    std::unique_ptr<Connection> next, last;
    // While the first of three requests is served, the other controllers send
    // one each and two more connections arrive.
    on_first_identify = [&] {
        amity_fake::advance_ms(1);
        for (const auto &controller : controllers) controller->send_all(pairings_request(HAP_METHOD_LIST_PAIRINGS));
        next = std::make_unique<Connection>();
        last = std::make_unique<Connection>();
    };
    const std::string accessories = "GET /accessories HTTP/1.1\r\nHost: amity\r\n\r\n";
    quietest->send_all(identify_requests(1) + accessories + accessories);
    for (const auto &controller : controllers) CHECK(controller->response());
    server.wait_for(*last);
    CHECK(accessories_requests == 2);  // The second finds the server full.
    for (const auto &controller : controllers) CHECK(!controller->closed() && controller->controls());
    CHECK(server.sessions() == required && server.clients().size() == size_t(most));
}

// With only paired controllers connected, the one that was quiet the longest
// makes room, such as a phone that left the network. No other one does.
void quietest_controller() {
    CHECK(most > required);
    Server server;
    pair(0, "phone");
    Connections controllers;
    const auto open = [&] {
        amity_fake::advance_ms(1);
        controllers.push_back(server.open("phone"));
    };
    const auto use = [&](int index) {
        amity_fake::advance_ms(1);
        return controllers[index]->controls();
    };
    const auto check_open = [&](std::set<size_t> gone) {
        for (size_t i = 0; i < controllers.size(); ++i) CHECK(controllers[i]->closed() == bool(gone.count(i)));
        CHECK(server.sessions() == int(controllers.size() - gone.size()));
    };
    for (int i = 0; i < most; ++i) open();
    check_open({});
    CHECK(use(3) && use(0) && use(2));
    open();
    check_open({1});
    CHECK(use(4));
    // One that just proved its pairing is not a quiet one.
    open();
    check_open({1, 5});
    open();
    check_open({1, 5, 6});
    // A stranger can take a ninth controller's place, but no more.
    Connections strangers;
    for (int i = 0; i < 2 * places; ++i) strangers.push_back(server.open());
    check_open({1, 5, 6, 7});
    CHECK(server.sessions() == required);
}

// Removing Amity from Apple Home answers the request, then closes every
// connection of every controller, although the server queues only six calls.
void home_removed() {
    Server server;
    pair(0, "hub");
    pair(1, "guest", false);
    Connections controllers;
    for (int i = 0; i < most; ++i) controllers.push_back(server.open(i % 2 ? "guest" : "hub"));
    CHECK(controllers[0]->pairings(HAP_METHOD_REMOVE_PAIRING, tlv(kTLVType_Identifier, "hub")) ==
          tlv(kTLVType_State, "\x02"));
    CHECK(all_closed(controllers) && server.sessions() == 0 && server.clients().empty());
    CHECK(!hap_priv.controllers[0].valid && !hap_priv.controllers[1].valid);
}

// Removing one controller closes all of its connections and no other.
void controller_removed() {
    Server server;
    pair(0, "hub");
    pair(1, "phone");
    const auto hub = server.open("hub");
    Connections phones;
    for (int i = 1; i < most; ++i) phones.push_back(server.open("phone"));
    CHECK(hub->pairings(HAP_METHOD_REMOVE_PAIRING, tlv(kTLVType_Identifier, "phone")) == tlv(kTLVType_State, "\x02"));
    CHECK(all_closed(phones) && server.sessions() == 1 && hub->controls());
    CHECK(disconnected == std::vector<std::string>(phones.size(), "phone"));
}

// Requests that a controller sent together are not served once its connection
// was closed, although they are already decrypted. The one that was being served
// is still answered.
void closed_requests() {
    Server server;
    pair(0, "hub");
    pair(1, "phone");
    const auto hub = server.open("hub"), phone = server.open("phone");
    on_first_identify = [] {
        hap_amity_lock();
        hap_close_sessions_of_ctrl(&hap_priv.controllers[1]);
        hap_amity_unlock();
    };
    // Each is longer than what the server reads ahead.
    phone->send_all(identify_requests(4, 200));
    CHECK(phone->response() == already_paired);
    CHECK(phone->closed(patience) && server.sessions() == 1 && identified == 1);
    CHECK(hub->controls());
}

// Removing the pairings from Amity's side closes every connection, even while
// notifications fill the server's queue.
void queue_full() {
    Server server;
    pair(0, "phone");
    Connections controllers;
    for (int i = 0; i < most; ++i) controllers.push_back(server.open("phone"));
    hap_amity_lock();
    for (int i = 0; i < 2 * CONFIG_LWIP_UDP_RECVMBOX_SIZE; ++i) hap_http_send_notif();
    CHECK(amity_fake::logged("work not queued"));
    CHECK(hap_amity_remove_pairings() == HAP_SUCCESS);
    hap_amity_unlock();
    CHECK(all_closed(controllers) && server.sessions() == 0 && server.clients().empty());
    CHECK(notifications == CONFIG_LWIP_UDP_RECVMBOX_SIZE);
}

// A connection that takes the place of one that left while it was about to be
// closed is not closed in its stead.
void place_reused() {
    Server server;
    pair(0, "phone");
    const auto other = server.open("phone");
    auto leaving = server.open("phone");
    hap_amity_lock();
    for (int i = 1; i < CONFIG_LWIP_UDP_RECVMBOX_SIZE; ++i) hap_http_send_notif();
    hap_close_session(hap_priv.sessions[1]);
    leaving->leave();
    auto next = std::make_unique<Connection>();
    hap_amity_unlock();
    next->verify("phone");
    server.settle();
    CHECK(next->controls() && other->controls() && server.sessions() == 2);
}

// A controller that leaves the network while the accessories are sent to it
// holds the others until one record was not taken in time, and not again for
// each later part. Nothing follows that record, and the connection is closed.
void unread_response() {
    Server server;
    pair(0, "phone");
    pair(1, "tablet");
    const auto tablet = server.open("tablet");
    hap_priv.cfg.send_timeout = 1;
    const int buffer = 16384;
    Connection phone(buffer);
    server.wait_for(phone);
    phone.verify("phone");
    CHECK(!setsockopt(hap_priv.sessions[1]->conn_identifier, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)));
    phone.send_all("GET /accessories HTTP/1.1\r\nHost: amity\r\n\r\n");
    while (!accessories_requests) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto started = std::chrono::steady_clock::now();
    CHECK(tablet->controls());
    const auto waited = std::chrono::steady_clock::now() - started;
    // A record that was taken in part gets the time twice. The rest is slack.
    CHECK(waited < std::chrono::seconds(6));
    CHECK(server.sessions() == 1 && phone.ends_within_a_record());
    CHECK(disconnected == std::vector<std::string>{"phone"});
    CHECK(tablet->controls());
}

// A stranger that sends requests and does not read the answers holds everyone
// until one was not taken in time, and loses its connection although it still
// does not read. One that took its answer stays connected.
void unread_identify(bool paired) {
    Server server;
    if (paired) pair(0, "phone");
    const auto reader = server.open();
    reader->send_all(identify_requests(1));
    CHECK(reader->answered(patience));
    const int buffer = 16384;  // Keeps the system from choosing a size as it goes.
    Connection stranger(buffer);
    server.wait_for(stranger);
    const int accepted = server.clients().at(stranger.port());
    const timeval second{1, 0};
    CHECK(!setsockopt(accepted, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)) &&
          !setsockopt(accepted, SOL_SOCKET, SO_SNDTIMEO, &second, sizeof(second)));
    // Almost all that the connection can hold, as if for earlier requests.
    const std::string answers(4096, 'a');
    while (send(accepted, answers.data(), answers.size(), 0) > 0) {}
    stranger.send_all(identify_requests(500));
    const auto started = std::chrono::steady_clock::now();
    // An answer that was taken in part gets the time twice. The rest is slack.
    while (server.clients().count(stranger.port()))
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(6));
    CHECK(server.clients().count(reader->port()));
}

// Sends bytes, one each second, until the controller's request is answered.
// Returns how many seconds that took.
int drip_until_answered(Connection &slow, const std::string &bytes, const Connection &controller) {
    int seconds = 0;
    while (!controller.answered(std::chrono::milliseconds(50))) {
        CHECK(size_t(seconds) < bytes.size());
        slow.send_bytes(bytes.substr(seconds++, 1));
        amity_fake::advance_ms(1000);
    }
    return seconds;
}

// Returns once the server has begun to read a request head.
void wait_for_head() {
    const auto reading = [] {
        const auto timers = amity_fake::timers();
        return std::any_of(timers.begin(), timers.end(), [](const auto &timer) { return timer.armed; });
    };
    const auto deadline = std::chrono::steady_clock::now() + patience;
    while (!reading()) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// A request head that never ends holds the controllers for five seconds and
// loses its connection, whether it comes from a stranger or a controller.
void slow_heads() {
    Server server;
    pair(0, "phone");
    pair(1, "tablet");
    const auto phone = server.open("phone"), tablet = server.open("tablet"), stranger = server.open();
    const std::string head = "GET /accessories HTTP/1.1\r\nPadding: " + std::string(200, 'x');
    for (Connection *slow : {stranger.get(), tablet.get()}) {
        const auto bytes = slow->sealed(head);
        slow->send_bytes(bytes.substr(0, 1));
        wait_for_head();
        phone->send_all(pairings_request(HAP_METHOD_LIST_PAIRINGS));
        CHECK(drip_until_answered(*slow, bytes.substr(1, 20), *phone) >= 5);
        CHECK(phone->response() && slow->closed(patience) && phone->controls());
    }
    CHECK(server.sessions() == 1 && server.clients().size() == 1);
}

// Only the time that a head takes counts, not the time between requests: a
// controller may stay quiet for hours, and send a request in pieces.
void slow_controller() {
    Server server;
    pair(0, "phone");
    const auto phone = server.open("phone"), stranger = server.open();
    for (int request = 0; request < 3; ++request) {
        amity_fake::advance_ms(5 * 3600 * 1000);
        const auto bytes = phone->sealed(pairings_request(HAP_METHOD_LIST_PAIRINGS));
        for (size_t sent = 0; sent < bytes.size(); sent += 30) {
            phone->send_bytes(bytes.substr(sent, 30));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            amity_fake::advance_ms(1000);
        }
        CHECK(phone->response() && !stranger->closed());
    }
    stranger->verify("phone");
    CHECK(stranger->controls() && server.sessions() == 2);
}

}  // namespace

int main(int argc, char **argv) {
    return amity_test::run(argc, argv, {
        {"idle-strangers", idle_strangers},
        {"oldest-stranger", oldest_stranger},
        {"place-of-older", place_of_older},
        {"pipelined-stranger", pipelined_stranger},
        {"pipelined-controller", pipelined_controller},
        {"quietest-controller", quietest_controller},
        {"home-removed", home_removed},
        {"controller-removed", controller_removed},
        {"closed-requests", closed_requests},
        {"queue-full", queue_full},
        {"place-reused", place_reused},
        {"unread-response", unread_response},
        {"unread-identify-paired", [] { unread_identify(true); }},
        {"unread-identify-unpaired", [] { unread_identify(false); }},
        {"slow-heads", slow_heads},
        {"slow-controller", slow_controller},
    });
}
