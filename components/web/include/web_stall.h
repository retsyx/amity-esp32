/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
#include "esp_http_server.h"
#ifdef __cplusplus
extern "C" {
#endif
// httpd_start() and httpd_stop() for HomeKit's server, which serves every
// controller from one task. Each request head gets the deadline that it gets
// on the administration page's server, so a slow client cannot hold the others.
esp_err_t web_stall_start_homekit(httpd_handle_t *server,const httpd_config_t *config);
esp_err_t web_stall_stop_homekit(httpd_handle_t server);
#ifdef __cplusplus
}
#endif
