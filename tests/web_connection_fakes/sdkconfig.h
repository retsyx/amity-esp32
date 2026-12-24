/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// The Amity build's configuration for the SDK's HTTP server, which the web
// server's values leave out. It listens on IPv4 and reports no events here.
#include "../web_server_fakes/sdkconfig.h"
#undef CONFIG_LWIP_IPV6
#undef CONFIG_HTTPD_ENABLE_EVENTS
#define CONFIG_LWIP_IPV4 1
#define CONFIG_LWIP_NETIF_LOOPBACK 1
#define CONFIG_LWIP_UDP_RECVMBOX_SIZE 6
#define CONFIG_HTTPD_PURGE_BUF_LEN 32
#define CONFIG_HTTPD_ERR_RESP_NO_DELAY 1
// On the target, other SDK headers bring these in for the server.
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#define ESP_COMPILER_DIAGNOSTIC_PUSH_IGNORE(warning)
#define ESP_COMPILER_DIAGNOSTIC_POP(warning)
