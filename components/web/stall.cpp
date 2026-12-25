/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "stall.hpp"
#include "web_stall.h"
#include "esp_httpd_priv.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>
#include <sys/socket.h>
#include <utility>
namespace web::stall {
namespace {
std::atomic<httpd_data *> secure{nullptr},homekit{nullptr};
// The HTTPS server task while it runs a handler.
std::atomic<TaskHandle_t> responder{nullptr};
// Each server runs its phases on its own task, so each has its own deadline.
class Deadline {
public:
    esp_err_t prepare(const char *name) {
        if(timer)return ESP_OK;
        esp_timer_create_args_t args{};
        args.callback=expire;args.arg=this;args.name=name;
        return esp_timer_create(&args,&timer);
    }
    void arm(int socket,uint64_t timeout_us) {
        if(!timer)return;
        watched.store(socket);
        esp_timer_start_once(timer,timeout_us);
    }
    void disarm() {
        if(!timer)return;
        // Waits for a running expiry, so it never reaches a socket HTTPD reuses.
        esp_timer_stop_blocking(timer,portMAX_DELAY);
        watched.store(-1);
    }
private:
    static void expire(void *self) {shutdown(static_cast<Deadline *>(self)->watched.load(),SHUT_RDWR);}
    esp_timer_handle_t timer=nullptr;
    std::atomic<int> watched{-1};
};
Deadline secure_deadline,homekit_deadline;
// The deadline for request heads on this server; none on any other.
Deadline *head_deadline(const httpd_data *server) {
    if(server==secure.load())return &secure_deadline;
    if(server==homekit.load())return &homekit_deadline;
    return nullptr;
}
}
esp_err_t prepare() {return secure_deadline.prepare("https_stall");}
void serve(httpd_handle_t server) {secure.store(static_cast<httpd_data *>(server));}
void release(httpd_handle_t server) {
    auto *expected=static_cast<httpd_data *>(server);
    secure.compare_exchange_strong(expected,nullptr);
}
void arm(int socket,uint64_t timeout_us) {secure_deadline.arm(socket,timeout_us);}
void disarm() {secure_deadline.disarm();}
Response::Response(httpd_req_t *request,size_t size) {
    if(static_cast<httpd_data *>(request->handle)!=secure.load()||responder.load()!=xTaskGetCurrentTaskHandle())return;
    arm(httpd_req_to_sockfd(request),transfer_us(size));
    armed_=true;
}
Response::~Response() {if(armed_)disarm();}
}

extern "C" esp_err_t web_stall_start_homekit(httpd_handle_t *server,const httpd_config_t *config) {
    auto result=web::stall::homekit_deadline.prepare("homekit_stall");
    if(result==ESP_OK)result=httpd_start(server,config);
    if(result==ESP_OK)web::stall::homekit.store(static_cast<httpd_data *>(*server));
    return result;
}
extern "C" esp_err_t web_stall_stop_homekit(httpd_handle_t server) {
    const auto result=httpd_stop(server);
    if(result==ESP_OK)web::stall::homekit.store(nullptr);
    return result;
}

// The SDK calls each of these across source files, so the linker routes
// those calls here. HomeKit's server has only its request heads bounded, and
// other HTTPD servers pass through unchanged.
extern "C" {
esp_err_t __real_httpd_sess_new(httpd_data *server,int socket);
esp_err_t __real_httpd_sess_process(httpd_data *server,sock_db *session);
esp_err_t __real_httpd_sess_close_lru(httpd_data *server);
esp_err_t __real_httpd_req_new(httpd_data *server,sock_db *session);
esp_err_t __real_httpd_uri(httpd_data *server);
esp_err_t __real_httpd_req_delete(httpd_data *server);
// The SDK runs a session's TLS handshake as it accepts the connection. Leave
// it until the client has sent something. Until then the connection waits
// with the idle sessions, as the most recently used of them.
esp_err_t __wrap_httpd_sess_new(httpd_data *server,int socket) {
    if(server!=web::stall::secure.load())return __real_httpd_sess_new(server,socket);
    const auto open=std::exchange(server->config.open_fn,nullptr);
    const auto result=__real_httpd_sess_new(server,socket);
    server->config.open_fn=open;
    if(result==ESP_OK)httpd_sess_update_lru_counter(server,socket);
    return result;
}
// Runs when a session has something to read.
esp_err_t __wrap_httpd_sess_process(httpd_data *server,sock_db *session) {
    if(server!=web::stall::secure.load()||session->transport_ctx)return __real_httpd_sess_process(server,session);
    const auto result=server->config.open_fn(server,session->fd);
    if(result==ESP_OK)httpd_sess_update_lru_counter(server,session->fd);
    return result;
}
// Makes room for a waiting connection at once. The SDK queues the close, and
// queues a second one if it finds the connection still waiting before it reads
// its queue. That one would end the new session in the same place.
esp_err_t __wrap_httpd_sess_close_lru(httpd_data *server) {
    if(server!=web::stall::secure.load())return __real_httpd_sess_close_lru(server);
    return httpd_sess_close_lru_direct(server);
}
// From the session's first received byte until its head is routed.
esp_err_t __wrap_httpd_req_new(httpd_data *server,sock_db *session) {
    auto *const deadline=web::stall::head_deadline(server);
    if(!deadline)return __real_httpd_req_new(server,session);
    deadline->arm(session->fd,web::stall::head_us);
    const auto result=__real_httpd_req_new(server,session);
    deadline->disarm();
    return result;
}
// Routing ends the head. Handlers bound their own body reads; their
// responses are bounded by web::stall::Response.
esp_err_t __wrap_httpd_uri(httpd_data *server) {
    if(auto *const deadline=web::stall::head_deadline(server))deadline->disarm();
    if(server!=web::stall::secure.load())return __real_httpd_uri(server);
    web::stall::responder.store(xTaskGetCurrentTaskHandle());
    const auto result=__real_httpd_uri(server);
    web::stall::responder.store(nullptr);
    return result;
}
// A body the handler left unread is drained before the next request.
esp_err_t __wrap_httpd_req_delete(httpd_data *server) {
    if(server!=web::stall::secure.load()||!server->hd_req_aux.remaining_len)return __real_httpd_req_delete(server);
    web::stall::arm(httpd_req_to_sockfd(&server->hd_req),web::stall::transfer_us(server->hd_req_aux.remaining_len));
    const auto result=__real_httpd_req_delete(server);
    web::stall::disarm();
    return result;
}
}
