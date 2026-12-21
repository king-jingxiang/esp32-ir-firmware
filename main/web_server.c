// 板载 HTTP 服务：静态页面 + REST 接口
//   查询参数传参（不引入 JSON 解析库），响应手写 JSON
//   接口：GET /api/status|records|record|learn|schedules|scan
//         POST /api/learn|play|rename|schedule|wifi|time|reboot
//         DELETE /api/record|schedule

#include "web_server.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app.h"
#include "ir_core.h"
#include "ir_probe.h"
#include "ir_sched.h"
#include "ir_store.h"
#include "ir_types.h"
#include "wifi_mgr.h"

static const char *TAG = "web";

#define LEARN_TIMEOUT_MS 20000

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

static httpd_handle_t s_srv;
static char           s_learn_name[IR_NAME_LEN];
static bool           s_learn_pending;

/* -------------------------------------------------------------- 小工具 */

static bool jb(char *buf, size_t cap, size_t *len, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *len) {
        return false;
    }
    *len += (size_t)n;
    return true;
}

static void json_esc(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    if (cap < 2) {
        if (cap > 0) {
            dst[0] = 0;
        }
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; *p != 0 && o + 8 < cap; p++) {
        switch (*p) {
        case '"':
        case '\\':
            dst[o++] = '\\';
            dst[o++] = (char)*p;
            break;
        case '\n':
            dst[o++] = '\\';
            dst[o++] = 'n';
            break;
        case '\r':
            dst[o++] = '\\';
            dst[o++] = 'r';
            break;
        case '\t':
            dst[o++] = '\\';
            dst[o++] = 't';
            break;
        default:
            if (*p < 0x20) {
                o += (size_t)snprintf(dst + o, cap - o, "\\u%04x", *p);
            } else {
                dst[o++] = (char)*p;
            }
        }
    }
    dst[o] = 0;
}

/** 截断到 IR_NAME_LEN，并回退到 UTF-8 字符边界 */
static void name_copy(char *dst, const char *src)
{
    memset(dst, 0, IR_NAME_LEN);
    if (src == NULL) {
        return;
    }
    size_t n = strlen(src);
    if (n > IR_NAME_LEN - 1) {
        n = IR_NAME_LEN - 1;
        while (n > 0 && (((uint8_t)src[n]) & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
}

static void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p != 0; p++) {
        if (*p == '+') {
            *o++ = ' ';
        } else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

static bool q_get(httpd_req_t *req, const char *key, char *out, size_t cap)
{
    char query[512];
    out[0] = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(query, key, out, cap) != ESP_OK) {
        return false;
    }
    url_decode(out);
    return true;
}

static int q_int(httpd_req_t *req, const char *key, int def)
{
    char v[24];
    if (!q_get(req, key, v, sizeof(v)) || v[0] == 0) {
        return def;
    }
    return atoi(v);
}

static esp_err_t send_json(httpd_req_t *req, const char *body)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t send_err(httpd_req_t *req, const char *msg)
{
    char body[192];
    char esc[128];
    json_esc(esc, sizeof(esc), msg);
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", esc);
    httpd_resp_set_status(req, "400 Bad Request");
    return send_json(req, body);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    return send_json(req, "{\"ok\":true}");
}

static uint32_t frame_ms(const ir_frame_t *f)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < f->count; i++) {
        sum += f->dur[i];
    }
    return sum / 1000;
}

/* ----------------------------------------------------------------- 页面 */

static esp_err_t handler_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    size_t len = (size_t)(index_html_end - index_html_start) - 1;   // 去掉结尾的 0
    return httpd_resp_send(req, (const char *)index_html_start, len);
}

/* ---------------------------------------------------------------- 状态 */

static esp_err_t handler_status(httpd_req_t *req)
{
    char buf[768];
    size_t len = 0;
    char now[32] = "-";
    time_t t = time(NULL);
    if (time_is_valid()) {
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(now, sizeof(now), "%Y-%m-%d %H:%M:%S", &tm);
    }
    ir_pins_t pins = { -1, -1 };
    ir_pins_load(&pins);

    if (!jb(buf, sizeof(buf), &len, "{\"state\":\"%s\",\"ssid\":\"", wifi_mgr_state_str())) {
        return send_err(req, "buffer");
    }
    char esc[160];
    json_esc(esc, sizeof(esc), wifi_mgr_ssid());
    jb(buf, sizeof(buf), &len, "%s\",\"ip\":\"%s\",\"rssi\":%d,\"ap\":\"%s\",", esc, wifi_mgr_ip(),
       wifi_mgr_online() ? wifi_mgr_rssi() : 0, wifi_mgr_ap_ssid());
    jb(buf, sizeof(buf), &len, "\"time\":%ld,\"time_valid\":%s,\"now\":\"%s\",", (long)t,
       time_is_valid() ? "true" : "false", now);
    jb(buf, sizeof(buf), &len, "\"heap\":%u,\"uptime\":%lld,\"tx_ready\":%s,", (unsigned)esp_get_free_heap_size(),
       esp_timer_get_time() / 1000000, ir_core_tx_ready() ? "true" : "false");
    jb(buf, sizeof(buf), &len, "\"rx\":%d,\"tx\":%d,\"records\":%d,\"schedules\":", pins.rx, pins.tx,
       ir_store_count());

    ir_sched_item_t tmp[IR_MAX_SCHEDULES];
    int nsch = ir_sched_list(tmp, IR_MAX_SCHEDULES);
    jb(buf, sizeof(buf), &len, "%d,", nsch);

    const char *st = "idle";
    switch (ir_core_learn_state()) {
    case IR_LEARN_ARMED:
        st = "armed";
        break;
    case IR_LEARN_DONE:
        st = "done";
        break;
    case IR_LEARN_TIMEOUT:
        st = "timeout";
        break;
    default:
        break;
    }
    jb(buf, sizeof(buf), &len, "\"learn\":\"%s\"}", st);

    return send_json(req, buf);
}

/* ---------------------------------------------------------------- 记录 */

static esp_err_t handler_records(httpd_req_t *req)
{
    ir_meta_t list[IR_MAX_RECORDS];
    int n = ir_store_list(list, IR_MAX_RECORDS);

    char *buf = malloc(320 + (size_t)n * 224);
    if (buf == NULL) {
        return send_err(req, "内存不足");
    }
    size_t cap = 320 + (size_t)n * 224;
    size_t len = 0;
    char esc[IR_NAME_LEN * 2];
    jb(buf, cap, &len, "{\"items\":[");
    for (int i = 0; i < n; i++) {
        json_esc(esc, sizeof(esc), list[i].name);
        jb(buf, cap, &len,
           "%s{\"slot\":%d,\"name\":\"%s\",\"segments\":%u,\"freq\":%u,\"ms\":%lu,\"updated\":%lu}",
           i ? "," : "", list[i].slot, esc, list[i].count, list[i].freq_khz,
           (unsigned long)list[i].ms, (unsigned long)list[i].updated);
    }
    jb(buf, cap, &len, "]}");

    esp_err_t err = send_json(req, buf);
    free(buf);
    return err;
}

static esp_err_t handler_record_get(httpd_req_t *req)
{
    int slot = q_int(req, "slot", -1);
    ir_meta_t m;
    ir_frame_t f;
    if (!ir_store_meta(slot, &m) || !ir_store_get(slot, &f)) {
        return send_err(req, "没有这条记录");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char esc[IR_NAME_LEN * 2];
    json_esc(esc, sizeof(esc), m.name);
    char head[256];
    int hn = snprintf(head, sizeof(head),
                      "{\"slot\":%d,\"name\":\"%s\",\"freq\":%u,\"segments\":%u,\"ms\":%u,\"dur\":[", slot,
                      esc, f.freq_khz, f.count, (unsigned)frame_ms(&f));
    httpd_resp_send_chunk(req, head, hn);

    char tmp[16];
    for (size_t i = 0; i < f.count; i++) {
        int n = snprintf(tmp, sizeof(tmp), i ? ",%u" : "%u", (unsigned)f.dur[i]);
        httpd_resp_send_chunk(req, tmp, n);
    }
    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handler_record_delete(httpd_req_t *req)
{
    int slot = q_int(req, "slot", -1);
    if (!ir_store_delete(slot)) {
        return send_err(req, "删除失败");
    }
    return send_ok(req);
}

static esp_err_t handler_rename(httpd_req_t *req)
{
    int slot = q_int(req, "slot", -1);
    char raw[256];      // 取值要先装下百分号编码后的原文（1 个汉字=9 字符）
    char name[IR_NAME_LEN];
    if (!q_get(req, "name", raw, sizeof(raw)) || raw[0] == 0) {
        return send_err(req, "名字不能为空");
    }
    name_copy(name, raw);
    if (!ir_store_rename(slot, name)) {
        return send_err(req, "改名失败");
    }
    return send_ok(req);
}

/* ---------------------------------------------------------------- 录制 */

static esp_err_t handler_learn_post(httpd_req_t *req)
{
    if (!ir_core_tx_ready()) {
        return send_err(req, "红外发射脚未就绪");
    }
    char name[256];
    if (!q_get(req, "name", name, sizeof(name)) || name[0] == 0) {
        return send_err(req, "请先给按键起个名字");
    }
    name_copy(s_learn_name, name);
    s_learn_pending = true;
    ir_core_learn_clear();
    if (ir_core_learn_start(LEARN_TIMEOUT_MS) != ESP_OK) {
        s_learn_pending = false;
        return send_err(req, "接收通道未就绪");
    }
    return send_ok(req);
}

static esp_err_t handler_learn_get(httpd_req_t *req)
{
    char buf[256];
    ir_learn_state_t st = ir_core_learn_state();
    int slot = -1;
    unsigned segs = 0;
    uint32_t ms = 0;
    const char *state = "idle";

    if (st == IR_LEARN_DONE) {
        ir_frame_t f;
        if (s_learn_pending && ir_core_learn_copy(&f)) {
            slot = ir_store_save(-1, s_learn_name, &f);
            s_learn_pending = false;
            segs = f.count;
            ms = frame_ms(&f);
            if (slot >= 0) {
                state = "saved";
            } else {
                state = "full";
            }
            ir_core_learn_clear();
        }
    } else if (st == IR_LEARN_ARMED) {
        state = "armed";
    } else if (st == IR_LEARN_TIMEOUT) {
        state = "timeout";
        s_learn_pending = false;
        ir_core_learn_clear();
    }

    char name[IR_NAME_LEN * 2];
    json_esc(name, sizeof(name), s_learn_name);
    snprintf(buf, sizeof(buf), "{\"state\":\"%s\",\"slot\":%d,\"name\":\"%s\",\"segments\":%u,\"ms\":%u}",
             state, slot, name, segs, (unsigned)ms);
    return send_json(req, buf);
}

/* ---------------------------------------------------------------- 回放 */

static esp_err_t handler_play(httpd_req_t *req)
{
    int slot = q_int(req, "slot", -1);
    int repeat = q_int(req, "repeat", 1);
    if (!ir_core_tx_ready()) {
        return send_err(req, "红外发射脚未就绪");
    }
    ir_frame_t f;
    if (!ir_store_get(slot, &f)) {
        return send_err(req, "没有这条记录");
    }
    esp_err_t err = ir_core_play(&f, repeat);
    if (err != ESP_OK) {
        return send_err(req, "发射失败");
    }
    return send_ok(req);
}

/* ------------------------------------------------------------ 定时任务 */

static esp_err_t handler_schedules(httpd_req_t *req)
{
    ir_sched_item_t list[IR_MAX_SCHEDULES];
    int n = ir_sched_list(list, IR_MAX_SCHEDULES);

    size_t cap = 320 + (size_t)n * (200 + IR_MAX_STEPS * 96);
    char *buf = malloc(cap);
    if (buf == NULL) {
        return send_err(req, "内存不足");
    }
    size_t len = 0;
    char esc[IR_NAME_LEN * 2];
    jb(buf, cap, &len, "{\"items\":[");
    for (int i = 0; i < n; i++) {
        jb(buf, cap, &len,
           "%s{\"id\":%d,\"days\":%u,\"hour\":%u,\"minute\":%u,\"enabled\":%s,\"steps\":[", i ? "," : "",
           list[i].id, list[i].days, list[i].hour, list[i].minute, list[i].enabled ? "true" : "false");
        for (int s = 0; s < list[i].step_count; s++) {
            ir_meta_t m;
            const char *name = "";
            if (ir_store_meta(list[i].steps[s].slot, &m)) {
                json_esc(esc, sizeof(esc), m.name);
                name = esc;
            }
            jb(buf, cap, &len, "%s{\"slot\":%u,\"name\":\"%s\",\"repeat\":%u,\"gap\":%u}", s ? "," : "",
               list[i].steps[s].slot, name, list[i].steps[s].repeat, list[i].steps[s].gap_ms);
        }
        jb(buf, cap, &len, "]}");
    }
    jb(buf, cap, &len, "]}");

    esp_err_t err = send_json(req, buf);
    free(buf);
    return err;
}

/** 解析 steps=槽位x次数x间隔,槽位x次数x间隔…（次数/间隔可省略） */
static int parse_steps(const char *raw, ir_sched_step_t *out, int max)
{
    int n = 0;
    const char *p = raw;
    while (*p != 0 && n < max) {
        char *end = NULL;
        long slot = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        p = end;
        while (*p == ' ') {
            p++;
        }
        long rep = 1;
        long gap = IR_STEP_GAP_MS;
        if (*p == 'x' || *p == 'X') {
            rep = strtol(p + 1, &end, 10);
            if (end == p + 1) {
                break;
            }
            p = end;
            while (*p == ' ') {
                p++;
            }
            if (*p == 'x' || *p == 'X') {
                gap = strtol(p + 1, &end, 10);
                if (end == p + 1) {
                    break;
                }
                p = end;
            }
        }
        while (*p == ',' || *p == ' ') {
            p++;
        }
        if (slot < 0 || slot >= IR_MAX_RECORDS) {
            continue;
        }
        if (rep < 1) {
            rep = 1;
        }
        if (rep > IR_STEP_REPEAT_MAX) {
            rep = IR_STEP_REPEAT_MAX;
        }
        if (gap < 100) {
            gap = 100;
        }
        if (gap > 20000) {
            gap = 20000;
        }
        out[n].slot = (uint8_t)slot;
        out[n].repeat = (uint8_t)rep;
        out[n].gap_ms = (uint16_t)gap;
        n++;
    }
    return n;
}

static esp_err_t handler_schedule_post(httpd_req_t *req)
{
    ir_sched_item_t it;
    memset(&it, 0, sizeof(it));
    it.id = q_int(req, "id", -1);
    it.days = (uint8_t)q_int(req, "days", 0x7F);
    it.hour = (uint8_t)q_int(req, "hour", 0);
    it.minute = (uint8_t)q_int(req, "minute", 0);
    it.enabled = (uint8_t)q_int(req, "enabled", 1);
    if (it.days == 0) {
        return send_err(req, "至少选一天");
    }

    ir_sched_step_t steps[IR_MAX_STEPS];
    int n = 0;
    char raw[384];
    if (q_get(req, "steps", raw, sizeof(raw)) && raw[0] != 0) {
        n = parse_steps(raw, steps, IR_MAX_STEPS);
    } else {
        // 兼容老调用方式：只给 slot，就当成「一次」
        int slot = q_int(req, "slot", -1);
        if (slot >= 0) {
            snprintf(raw, sizeof(raw), "%dx1x%d", slot, IR_STEP_GAP_MS);
            n = parse_steps(raw, steps, IR_MAX_STEPS);
        }
    }
    if (n <= 0) {
        return send_err(req, "至少添加一个步骤");
    }
    for (int i = 0; i < n; i++) {
        ir_meta_t m;
        if (!ir_store_meta(steps[i].slot, &m)) {
            return send_err(req, "步骤里包含已删除的按键");
        }
    }
    memcpy(it.steps, steps, sizeof(steps[0]) * (size_t)n);
    it.step_count = (uint8_t)n;

    int id = ir_sched_save(&it);
    if (id < 0) {
        return send_err(req, "保存失败（任务已满？）");
    }

    char buf[48];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"id\":%d}", id);
    return send_json(req, buf);
}

static esp_err_t handler_schedule_delete(httpd_req_t *req)
{
    int id = q_int(req, "id", -1);
    if (!ir_sched_delete(id)) {
        return send_err(req, "删除失败");
    }
    return send_ok(req);
}

/* -------------------------------------------------------------- 系统 */

static esp_err_t handler_scan(httpd_req_t *req)
{
    wifi_ap_t list[16];
    int n = wifi_mgr_scan(list, 16);
    if (n < 0) {
        return send_err(req, "扫描失败，请稍后再试");
    }
    size_t cap = 128 + (size_t)n * 96;
    char *buf = malloc(cap);
    if (buf == NULL) {
        return send_err(req, "内存不足");
    }
    size_t len = 0;
    char esc[96];
    jb(buf, cap, &len, "{\"items\":[");
    for (int i = 0; i < n; i++) {
        json_esc(esc, sizeof(esc), list[i].ssid);
        jb(buf, cap, &len, "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%u}", i ? "," : "", esc, list[i].rssi,
           list[i].auth);
    }
    jb(buf, cap, &len, "]}");
    esp_err_t err = send_json(req, buf);
    free(buf);
    return err;
}

static esp_err_t handler_wifi_post(httpd_req_t *req)
{
    char ssid[256];
    char pass[256];
    if (!q_get(req, "ssid", ssid, sizeof(ssid)) || ssid[0] == 0) {
        return send_err(req, "SSID 不能为空");
    }
    q_get(req, "pass", pass, sizeof(pass));
    wifi_mgr_set_creds(ssid, pass);
    return send_json(req, "{\"ok\":true,\"msg\":\"已保存，正在连接新的 WiFi\"}");
}

static esp_err_t handler_time_post(httpd_req_t *req)
{
    long long epoch = (long long)q_int(req, "epoch", 0);
    if (epoch <= 1600000000LL) {
        return send_err(req, "时间不合法");
    }
    time_set_epoch((time_t)epoch);
    return send_ok(req);
}

static esp_err_t handler_reboot(httpd_req_t *req)
{
    send_ok(req);
    app_restart_soon(500);
    return ESP_OK;
}

/* ---------------------------------------------------------------- 启动 */

static const httpd_uri_t k_routes[] = {
    { .uri = "/",              .method = HTTP_GET,    .handler = handler_index },
    { .uri = "/api/status",    .method = HTTP_GET,    .handler = handler_status },
    { .uri = "/api/records",   .method = HTTP_GET,    .handler = handler_records },
    { .uri = "/api/record",    .method = HTTP_GET,    .handler = handler_record_get },
    { .uri = "/api/record",    .method = HTTP_DELETE, .handler = handler_record_delete },
    { .uri = "/api/rename",    .method = HTTP_POST,   .handler = handler_rename },
    { .uri = "/api/learn",     .method = HTTP_GET,    .handler = handler_learn_get },
    { .uri = "/api/learn",     .method = HTTP_POST,   .handler = handler_learn_post },
    { .uri = "/api/play",      .method = HTTP_POST,   .handler = handler_play },
    { .uri = "/api/schedules", .method = HTTP_GET,    .handler = handler_schedules },
    { .uri = "/api/schedule",  .method = HTTP_POST,   .handler = handler_schedule_post },
    { .uri = "/api/schedule",  .method = HTTP_DELETE, .handler = handler_schedule_delete },
    { .uri = "/api/scan",      .method = HTTP_GET,    .handler = handler_scan },
    { .uri = "/api/wifi",      .method = HTTP_POST,   .handler = handler_wifi_post },
    { .uri = "/api/time",      .method = HTTP_POST,   .handler = handler_time_post },
    { .uri = "/api/reboot",    .method = HTTP_POST,   .handler = handler_reboot },
};

esp_err_t web_server_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_uri_handlers = (uint16_t)(sizeof(k_routes) / sizeof(k_routes[0]));
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

    esp_err_t err = httpd_start(&s_srv, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 启动失败: %s", esp_err_to_name(err));
        return err;
    }
    for (size_t i = 0; i < sizeof(k_routes) / sizeof(k_routes[0]); i++) {
        httpd_register_uri_handler(s_srv, &k_routes[i]);
    }
    printf("[web] HTTP 服务已启动，端口 80\n");
    return ESP_OK;
}
