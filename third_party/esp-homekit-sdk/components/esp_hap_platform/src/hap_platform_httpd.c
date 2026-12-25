/*
 * ESPRESSIF MIT License
 *
 * Copyright (c) 2019 <ESPRESSIF SYSTEMS (SHANGHAI) PTE LTD>
 *
 * Permission is hereby granted for use on ESPRESSIF SYSTEMS products only, in which case,
 * it is free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the Software is furnished
 * to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */
#include <esp_http_server.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <errno.h>
#include <lwip/sockets.h>
#include "amity_hap.h"
#include "web_stall.h"

/* When the newest connection takes the last place, shut down another one: the
 * longest open one of those that have not proven a pairing, else the paired
 * controller that was quiet the longest. The server deletes it once it has
 * served the requests already read from it, and accepts no connection before a
 * place is free. Two places beyond the eight that HomeKit requires leave eight
 * to paired controllers. */
static void hap_platform_httpd_make_room(httpd_handle_t handle, int newest)
{
    int places[CONFIG_HAP_HTTP_MAX_OPEN_SOCKETS];
    const size_t capacity = sizeof(places) / sizeof(places[0]);
    size_t used = capacity;
    if (httpd_get_client_list(handle, &used, places) != ESP_OK || used < capacity) return;
    int quietest = -1;
    int64_t earliest = INT64_MAX;
    for (size_t i = 0; i < capacity; ++i) {
        if (places[i] == newest) continue;
        int64_t last_used = hap_amity_connection_last_used(httpd_sess_get_ctx(handle, places[i]));
        /* Without a proven pairing, before every controller and by number. */
        if (!last_used) last_used = INT64_MIN + (int64_t)(uintptr_t)httpd_sess_get_transport_ctx(handle, places[i]);
        if (last_used >= earliest) continue;
        earliest = last_used;
        quietest = places[i];
    }
    shutdown(quietest, SHUT_RDWR);
}

/* A connection's transport context is its number, so there is nothing to free.
 * Without this function the server would call free() on it. */
static void hap_platform_httpd_keep_number(void *number)
{
    (void)number;
}

static esp_err_t hap_platform_httpd_open(httpd_handle_t handle, int sockfd)
{
    static uintptr_t opened;
    httpd_sess_set_transport_ctx(handle, sockfd, (void *)++opened, hap_platform_httpd_keep_number);
    hap_platform_httpd_make_room(handle, sockfd);
    /* Apply before pairing as well as to the later encrypted session. HAP
     * responses and notifications send headers and payloads separately. */
    const int no_delay = 1;
    if (setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay)) < 0) {
        ESP_LOGW("hap_httpd", "Could not enable TCP_NODELAY: errno=%d", errno);
    }
    return ESP_OK;
}

httpd_handle_t *int_handle;
int hap_platform_httpd_start(httpd_handle_t *handle)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.task_priority  = tskIDLE_PRIORITY+5;
    config.stack_size         = CONFIG_HAP_HTTP_STACK_SIZE;
    /* Pairing shares RAM with BLE and authenticated member links. NVS work is
     * dispatched onto Amity's internal flash stack by the keystore platform. */
    config.task_caps          = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    config.server_port        = CONFIG_HAP_HTTP_SERVER_PORT;
    config.ctrl_port          = CONFIG_HAP_HTTP_CONTROL_PORT;
    config.max_open_sockets   = CONFIG_HAP_HTTP_MAX_OPEN_SOCKETS;
    config.max_uri_handlers   = CONFIG_HAP_HTTP_MAX_URI_HANDLERS;
    config.max_resp_headers   = 8;
    config.backlog_conn       = 5;
    /* The server would purge the least recently used connection, even a paired
     * controller's. hap_platform_httpd_make_room() chooses instead. */
    config.lru_purge_enable   = false;
    config.recv_wait_timeout  = 5;
    config.send_wait_timeout  = 5;
    config.open_fn            = hap_platform_httpd_open;

    esp_err_t err = web_stall_start_homekit(handle, &config);
    if (err == ESP_OK) {
        int_handle = handle;
    }
    return err;
}

int hap_platform_httpd_stop(httpd_handle_t *handle)
{
    esp_err_t err = web_stall_stop_homekit(*handle);
    if (err == ESP_OK) {
        int_handle = NULL;
    }
    return err;
}

int hap_platform_httpd_get_port()
{
    return CONFIG_HAP_HTTP_SERVER_PORT;
}

void * hap_platform_httpd_get_sess_ctx(httpd_req_t *req)
{
    if (req) {
        return req->sess_ctx;
    }
    return NULL;
}

esp_err_t hap_platform_httpd_set_sess_ctx(httpd_req_t *req, void *ctx, httpd_free_ctx_fn_t free_ctx, bool ignore_ctx_changes)
{
    if (req) {
        req->sess_ctx = ctx;
        req->free_ctx =  free_ctx;
#ifndef CONFIG_IDF_TARGET_ESP8266
        req->ignore_sess_ctx_changes = ignore_ctx_changes;
#endif
        return ESP_OK;
    }
    return ESP_FAIL;
}

static char * hap_platform_httpd_rqtype_to_string(int method)
{
    switch (method) {
        case HTTP_GET:
            return "GET";
        case HTTP_POST:
            return "POST";
        case HTTP_PUT:
            return "PUT";
        default:
            return "INVALID";
    }
}

const char *hap_platform_httpd_get_req_method(httpd_req_t *req)
{
    if (req) {
        return hap_platform_httpd_rqtype_to_string(req->method);
    }
    return NULL;
}

const char *hap_platform_httpd_get_req_uri(httpd_req_t *req)
{
    if (req) {
        return req->uri;
    }
    return NULL;
}

int hap_platform_httpd_get_content_len(httpd_req_t *req)
{
    if (req) {
        return req->content_len;
    }
    return -1;
}

httpd_handle_t *hap_platform_httpd_get_handle()
{
    return int_handle;
}
