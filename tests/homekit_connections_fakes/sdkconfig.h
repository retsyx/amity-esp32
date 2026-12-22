/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// The Amity build's configuration of the SDK's HTTP server and the HomeKit
// server's. CMake reads the connection and socket limits from
// sdkconfig.defaults. The ports are free ones the test picks.
#include <stdint.h>
// On the target, other SDK headers bring these in for the server.
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#define ESP_COMPILER_DIAGNOSTIC_PUSH_IGNORE(warning)
#define ESP_COMPILER_DIAGNOSTIC_POP(warning)

#define CONFIG_HTTPD_MAX_REQ_HDR_LEN 1024
#define CONFIG_HTTPD_MAX_URI_LEN 512
#define CONFIG_HTTPD_PURGE_BUF_LEN 32
#define CONFIG_HTTPD_ERR_RESP_NO_DELAY 1
#define CONFIG_LWIP_IPV4 1
#define CONFIG_LWIP_NETIF_LOOPBACK 1
#define CONFIG_LWIP_UDP_RECVMBOX_SIZE 6

#ifdef __cplusplus
extern "C" {
#endif
extern uint16_t homekit_test_server_port, homekit_test_control_port;
#ifdef __cplusplus
}
#endif
#define CONFIG_HAP_HTTP_SERVER_PORT homekit_test_server_port
#define CONFIG_HAP_HTTP_CONTROL_PORT homekit_test_control_port
#define CONFIG_HAP_HTTP_STACK_SIZE 12288
#define CONFIG_HAP_HTTP_MAX_URI_HANDLERS 16
