#pragma once

#include <stdbool.h>
#include <time.h>

#include "esp_err.h"

typedef enum {
    WIFI_ST_CONNECTING = 0,   // 正在连家里的 WiFi
    WIFI_ST_ONLINE,           // 已联网
    WIFI_ST_PORTAL,           // 配网热点模式
} wifi_state_t;

typedef struct {
    char    ssid[33];
    int8_t  rssi;
    uint8_t auth;
} wifi_ap_t;

void wifi_mgr_init(void);

wifi_state_t wifi_mgr_state(void);
const char  *wifi_mgr_state_str(void);
bool         wifi_mgr_online(void);
const char  *wifi_mgr_ip(void);
const char  *wifi_mgr_ssid(void);
const char  *wifi_mgr_ap_ssid(void);
int          wifi_mgr_rssi(void);

/** 保存新账号并立即重连 */
void wifi_mgr_set_creds(const char *ssid, const char *pass);

/** 扫描周围热点，返回数量，-1 表示失败 */
int wifi_mgr_scan(wifi_ap_t *out, int max);

/** 校时 */
bool time_is_valid(void);
void time_set_epoch(time_t epoch);
void time_start_sntp(void);
