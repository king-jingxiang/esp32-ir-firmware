#pragma once

#include "esp_err.h"

/** 启动 HTTP 服务（0.0.0.0:80，配网热点和局域网都可用） */
esp_err_t web_server_start(void);
