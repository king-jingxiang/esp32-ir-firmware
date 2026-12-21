// WiFi 管理：STA 连家里路由 + 连不上时开热点配网 + SNTP 校时
//   凭据存在 NVS 命名空间 wifi（ssid / pass），没有时用 menuconfig 的默认值

#include "wifi_mgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "sdkconfig.h"

#define NS_CFG        "wifi"
#define AP_PREFIX     "IR-Console-"
#define MAX_FAIL      3      // 连续失败这么多次就开热点，方便改密码
#define TIME_VALID_AT 1600000000

static char         s_ssid[33];
static char         s_pass[65];
static char         s_ip[16] = "0.0.0.0";
static char         s_ap_ssid[24];
static bool         s_ap_up;
static int          s_fail;
static wifi_state_t s_state = WIFI_ST_CONNECTING;
static bool         s_sntp_started;

/* ---------------------------------------------------------------- 凭据 */

static void copy_str(char *dst, size_t len, const char *src)
{
    if (src == NULL) {
        src = "";
    }
    size_t n = strlen(src);
    if (n >= len) {
        n = len - 1;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void creds_load(void)
{
    s_ssid[0] = 0;
    s_pass[0] = 0;

    nvs_handle_t h;
    if (nvs_open(NS_CFG, NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_ssid);
        nvs_get_str(h, "ssid", s_ssid, &n);
        n = sizeof(s_pass);
        nvs_get_str(h, "pass", s_pass, &n);
        nvs_close(h);
    }
    if (s_ssid[0] == 0 && nvs_open("ircfg", NVS_READONLY, &h) == ESP_OK) {
        // 兼容老固件：WiFi 凭据曾存放在 ircfg 命名空间
        size_t n = sizeof(s_ssid);
        nvs_get_str(h, "ssid", s_ssid, &n);
        n = sizeof(s_pass);
        nvs_get_str(h, "pass", s_pass, &n);
        nvs_close(h);
    }
    if (s_ssid[0] == 0 && strlen(CONFIG_IR_WIFI_SSID) > 0) {
        copy_str(s_ssid, sizeof(s_ssid), CONFIG_IR_WIFI_SSID);
        copy_str(s_pass, sizeof(s_pass), CONFIG_IR_WIFI_PASSWORD);
    }
}

static void creds_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(NS_CFG, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_commit(h);
    nvs_close(h);
    copy_str(s_ssid, sizeof(s_ssid), ssid);
    copy_str(s_pass, sizeof(s_pass), pass);
}

static void fill_sta_cfg(wifi_config_t *wc)
{
    memset(wc, 0, sizeof(*wc));
    copy_str((char *)wc->sta.ssid, sizeof(wc->sta.ssid), s_ssid);
    copy_str((char *)wc->sta.password, sizeof(wc->sta.password), s_pass);
    wc->sta.threshold.authmode = s_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    // 3 个 DTIM 周期醒一次收包：空闲电流明显下降，代价是页面响应多约 300ms
    wc->sta.listen_interval = 3;
}

/* ------------------------------------------------------------ 热点配网 */

static void start_portal(const char *why)
{
    if (s_ap_up) {
        return;
    }
    wifi_config_t ac;
    memset(&ac, 0, sizeof(ac));
    copy_str((char *)ac.ap.ssid, sizeof(ac.ap.ssid), s_ap_ssid);
    ac.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ac.ap.channel = 1;
    ac.ap.max_connection = 2;
    ac.ap.authmode = WIFI_AUTH_OPEN;

    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ac);
    s_ap_up = true;
    s_state = WIFI_ST_PORTAL;
    printf("\n[wifi] %s\n", why);
    printf("[wifi] 手机/电脑连热点 “%s”（无密码），浏览器打开 http://192.168.4.1 填 WiFi 账号密码\n\n",
           s_ap_ssid);
}

static void stop_portal(void)
{
    if (!s_ap_up) {
        return;
    }
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_up = false;
    printf("[wifi] 配网热点已关闭\n");
}

/* ------------------------------------------------------------ 事件处理 */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_ssid[0]) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_state = s_ap_up ? WIFI_ST_PORTAL : WIFI_ST_CONNECTING;
        s_fail++;
        if (s_fail == 1 || s_fail % 10 == 0) {
            printf("[wifi] 掉线/连不上（第 %d 次），继续重试\n", s_fail);
        }
        if (s_fail >= MAX_FAIL) {
            start_portal("连不上家里的 WiFi，先开热点让你重新配网");
        }
        if (s_ssid[0]) {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_fail = 0;
        s_state = WIFI_ST_ONLINE;
        printf("[wifi] 已联网 IP=%s，浏览器打开 http://%s\n", s_ip, s_ip);
        stop_portal();
        time_start_sntp();
    }
}

/* ---------------------------------------------------------------- 初始化 */

void wifi_mgr_init(void)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), AP_PREFIX "%02X%02X", mac[4], mac[5]);

    creds_load();

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&ic);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL, NULL);

    wifi_config_t wc;
    fill_sta_cfg(&wc);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);  // 射频按 DTIM 收包，配合 light sleep 降待机电流
    esp_wifi_start();

    printf("[wifi] 目标 SSID：%s\n", s_ssid[0] ? s_ssid : "(未配置)");
    if (!s_ssid[0]) {
        start_portal("还没有 WiFi 账号");
    }
}

wifi_state_t wifi_mgr_state(void)
{
    return s_state;
}

const char *wifi_mgr_state_str(void)
{
    switch (s_state) {
    case WIFI_ST_ONLINE:
        return "online";
    case WIFI_ST_PORTAL:
        return "portal";
    default:
        return "connecting";
    }
}

bool wifi_mgr_online(void)
{
    return s_state == WIFI_ST_ONLINE;
}

const char *wifi_mgr_ip(void)
{
    return s_ip;
}

const char *wifi_mgr_ssid(void)
{
    return s_ssid;
}

const char *wifi_mgr_ap_ssid(void)
{
    return s_ap_ssid;
}

int wifi_mgr_rssi(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return ap.rssi;
    }
    return 0;
}

void wifi_mgr_set_creds(const char *ssid, const char *pass)
{
    creds_save(ssid, pass ? pass : "");

    wifi_config_t wc;
    fill_sta_cfg(&wc);
    s_fail = 0;
    s_state = WIFI_ST_CONNECTING;
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_connect();
    printf("[wifi] 新账号已保存：%s，正在重连\n", s_ssid);
}

int wifi_mgr_scan(wifi_ap_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return -1;
    }
    if (max > 16) {
        max = 16;
    }
    wifi_scan_config_t sc = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
    };
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        return -1;
    }
    wifi_ap_record_t *recs = calloc((size_t)max, sizeof(wifi_ap_record_t));
    if (recs == NULL) {
        return -1;
    }
    uint16_t num = (uint16_t)max;
    esp_wifi_scan_get_ap_records(&num, recs);

    int n = 0;
    for (int i = 0; i < num && n < max; i++) {
        if (recs[i].ssid[0] == 0) {
            continue;
        }
        copy_str(out[n].ssid, sizeof(out[n].ssid), (const char *)recs[i].ssid);
        out[n].rssi = recs[i].rssi;
        out[n].auth = (uint8_t)recs[i].authmode;
        n++;
    }
    free(recs);
    return n;
}

/* ---------------------------------------------------------------- 时间 */

bool time_is_valid(void)
{
    return time(NULL) > TIME_VALID_AT;
}

void time_set_epoch(time_t epoch)
{
    if (epoch < TIME_VALID_AT) {
        return;
    }
    struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    printf("[time] 已按浏览器时间校准：%ld\n", (long)epoch);
}

void time_start_sntp(void)
{
    if (s_sntp_started) {
        return;
    }
    s_sntp_started = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_init();
    printf("[time] 已启动 NTP 校时\n");
}
