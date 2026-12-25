/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// What the functions cut from esp_hap_ip_services.c use, and their
// declarations: the handlers lose their static there.
#include "sdkconfig.h"
#include "esp_hap_acc.h"
#include "esp_hap_controllers.h"
#include "esp_hap_database.h"
#include "esp_hap_main.h"
#include "esp_hap_network_io.h"
#include "esp_hap_pair_common.h"
#include "esp_hap_pair_setup.h"
#include "esp_hap_pair_verify.h"
#include "esp_hap_pairings.h"
#include "esp_mfi_debug.h"
#include "amity_hap.h"
#include "hap_platform_httpd.h"
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>

typedef struct {
    const char *data;
    size_t size;
    size_t offset;
} hap_request_body_t;

int hap_httpd_get_data(httpd_req_t *req, char *buffer, int len);
int hap_http_pair_verify_handler(httpd_req_t *req);
int hap_http_pairings_handler(httpd_req_t *req);
int hap_http_get_accessories(httpd_req_t *req);
int hap_http_post_identify(httpd_req_t *req);
void hap_http_send_notif(void);
// The transport with the server's size_t, which is unsigned on the target.
static inline int encrypted_send(httpd_handle_t hd, int sockfd, const char *buf, size_t buf_len, int flags) {
    return hap_httpd_send(hd, sockfd, buf, (unsigned)buf_len, flags);
}
static inline int encrypted_recv(httpd_handle_t hd, int sockfd, char *buf, size_t buf_len, int flags) {
    return hap_httpd_recv(hd, sockfd, buf, (unsigned)buf_len, flags);
}
// The test's: what one queued notification sends, and the accessories.
void hap_send_notification_unlocked(void *arg);
int hap_prepare_json_database(char *buf, int bufsize, void (*flush)(char *text, void *priv), httpd_req_t *req);
