// 定时任务：每天 / 每周的某个时刻，按步骤序列依次播放按键
//   一个任务 = 最多 6 个步骤，每步「播放记录 × N 次，间隔 gap_ms」
//   典型用法：空调待机时第一下只唤醒 → 同一步 repeat=2 间隔 1 秒；
//             需要「先开机、再切模式」→ 两个步骤，步骤 1 间隔留 1~2 秒。
//   命名空间 irsched：mask(uint32 位图) + s0..s7 各一条（ver2，兼容 ver1）

#include "ir_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "nvs.h"

#include "ir_core.h"
#include "ir_store.h"
#include "ir_types.h"
#include "wifi_mgr.h"

static const char *TAG = "ir_sched";

#define NS_SCHED   "irsched"
#define KEY_MASK   "mask"
#define SCHED_VER  2
#define TICK_MS    15000

/** 当前存储格式 */
typedef struct __attribute__((packed)) {
    uint8_t  ver;
    uint8_t  enabled;
    uint8_t  days;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  step_count;
    uint8_t  rsv;
    uint32_t last_day;
    uint8_t  slot[IR_MAX_STEPS];
    uint8_t  repeat[IR_MAX_STEPS];
    uint16_t gap_ms[IR_MAX_STEPS];
} sched_blob_t;

/** 老格式（单键触发），读取时自动迁移 */
typedef struct __attribute__((packed)) {
    uint8_t  ver;
    uint8_t  enabled;
    uint8_t  days;
    uint8_t  hour;
    uint8_t  minute;
    int8_t   slot;
    uint8_t  rsv[2];
    uint32_t last_day;
} sched_blob_v1_t;

static uint32_t          s_mask;
static SemaphoreHandle_t s_lock;
static QueueHandle_t     s_queue;

static void slot_key(int id, char *buf, size_t len)
{
    snprintf(buf, len, "s%d", id);
}

static void clampi(int *v, int lo, int hi)
{
    if (*v < lo) {
        *v = lo;
    }
    if (*v > hi) {
        *v = hi;
    }
}

/** 读出一条任务；返回统一的新格式（自动迁移 ver1） */
static bool blob_read(int id, sched_blob_t *b)
{
    nvs_handle_t h;
    if (nvs_open(NS_SCHED, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    uint8_t raw[sizeof(sched_blob_t) + 16];
    size_t len = sizeof(raw);
    char key[8];
    slot_key(id, key, sizeof(key));
    esp_err_t err = nvs_get_blob(h, key, raw, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        return false;
    }

    if (raw[0] == SCHED_VER && len >= sizeof(sched_blob_t)) {
        memcpy(b, raw, sizeof(sched_blob_t));
    } else if (raw[0] == 1 && len >= sizeof(sched_blob_v1_t)) {
        sched_blob_v1_t old;
        memcpy(&old, raw, sizeof(old));
        memset(b, 0, sizeof(*b));
        b->ver = SCHED_VER;
        b->enabled = old.enabled;
        b->days = old.days;
        b->hour = old.hour;
        b->minute = old.minute;
        b->step_count = 1;
        b->last_day = old.last_day;
        b->slot[0] = (uint8_t)(old.slot < 0 ? 0 : old.slot);
        b->repeat[0] = 1;
        b->gap_ms[0] = IR_STEP_GAP_MS;
    } else {
        return false;
    }

    if (b->step_count < 1 || b->step_count > IR_MAX_STEPS) {
        return false;
    }
    for (int i = 0; i < b->step_count; i++) {
        if (b->slot[i] >= IR_MAX_RECORDS) {
            return false;
        }
        if (b->repeat[i] < 1) {
            b->repeat[i] = 1;
        }
        if (b->repeat[i] > IR_STEP_REPEAT_MAX) {
            b->repeat[i] = IR_STEP_REPEAT_MAX;
        }
        if (b->gap_ms[i] < 100) {
            b->gap_ms[i] = 100;
        }
    }
    return true;
}

static bool blob_write(int id, const sched_blob_t *b)
{
    nvs_handle_t h;
    if (nvs_open(NS_SCHED, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    char key[8];
    slot_key(id, key, sizeof(key));
    esp_err_t err = nvs_set_blob(h, key, b, sizeof(sched_blob_t));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

static void mask_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NS_SCHED, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u32(h, KEY_MASK, s_mask);
    nvs_commit(h);
    nvs_close(h);
}

void ir_sched_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_mask = 0;
    nvs_handle_t h;
    if (nvs_open(NS_SCHED, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, KEY_MASK, &s_mask);
        nvs_close(h);
    }
    if (s_mask & ~((1u << IR_MAX_SCHEDULES) - 1)) {
        s_mask = 0;
    }
    ESP_LOGI(TAG, "定时任务位图 0x%02x", (unsigned)s_mask);
}

int ir_sched_list(ir_sched_item_t *out, int max)
{
    int n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < IR_MAX_SCHEDULES && n < max; i++) {
        if (!(s_mask & (1u << i))) {
            continue;
        }
        sched_blob_t b;
        if (!blob_read(i, &b)) {
            continue;
        }
        memset(&out[n], 0, sizeof(out[n]));
        out[n].id = i;
        out[n].days = b.days;
        out[n].hour = b.hour;
        out[n].minute = b.minute;
        out[n].enabled = b.enabled;
        out[n].step_count = b.step_count;
        for (int s = 0; s < b.step_count; s++) {
            out[n].steps[s].slot = b.slot[s];
            out[n].steps[s].repeat = b.repeat[s];
            out[n].steps[s].gap_ms = b.gap_ms[s];
        }
        n++;
    }
    xSemaphoreGive(s_lock);
    return n;
}

int ir_sched_save(const ir_sched_item_t *in)
{
    if (in == NULL || in->hour > 23 || in->minute > 59 || in->days == 0) {
        return -1;
    }
    if (in->step_count < 1 || in->step_count > IR_MAX_STEPS) {
        return -1;
    }

    sched_blob_t b;
    memset(&b, 0, sizeof(b));
    b.ver = SCHED_VER;
    b.enabled = in->enabled ? 1 : 0;
    b.days = in->days & 0x7F;
    b.hour = in->hour;
    b.minute = in->minute;
    b.step_count = in->step_count;

    for (int i = 0; i < in->step_count; i++) {
        int slot = in->steps[i].slot;
        int rep = in->steps[i].repeat;
        int gap = in->steps[i].gap_ms;
        if (slot < 0 || slot >= IR_MAX_RECORDS) {
            return -1;
        }
        clampi(&rep, 1, IR_STEP_REPEAT_MAX);
        clampi(&gap, 100, 20000);
        b.slot[i] = (uint8_t)slot;
        b.repeat[i] = (uint8_t)rep;
        b.gap_ms[i] = (uint16_t)gap;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int id = in->id;
    if (id < 0 || id >= IR_MAX_SCHEDULES) {
        id = -1;
        for (int i = 0; i < IR_MAX_SCHEDULES; i++) {
            if (!(s_mask & (1u << i))) {
                id = i;
                break;
            }
        }
    }
    if (id < 0) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "定时任务已满（%d 条）", IR_MAX_SCHEDULES);
        return -1;
    }
    // 编辑已有任务时保留 last_day，避免当天又被触发一次
    sched_blob_t old;
    if ((s_mask & (1u << id)) && blob_read(id, &old)) {
        b.last_day = old.last_day;
    }
    if (!blob_write(id, &b)) {
        xSemaphoreGive(s_lock);
        return -1;
    }
    s_mask |= (1u << id);
    mask_save();
    xSemaphoreGive(s_lock);

    printf("[sched] 保存任务 #%d %02u:%02u days=0x%02X 步数=%u\n", id, b.hour, b.minute, b.days,
           b.step_count);
    for (int i = 0; i < b.step_count; i++) {
        printf("[sched]   步骤%d: 槽%u ×%u 间隔%ums\n", i + 1, b.slot[i], b.repeat[i],
               b.gap_ms[i]);
    }
    return id;
}

bool ir_sched_delete(int id)
{
    if (id < 0 || id >= IR_MAX_SCHEDULES) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    nvs_handle_t h;
    if (nvs_open(NS_SCHED, NVS_READWRITE, &h) == ESP_OK) {
        char key[8];
        slot_key(id, key, sizeof(key));
        nvs_erase_key(h, key);
        nvs_commit(h);
        nvs_close(h);
    }
    s_mask &= ~(1u << id);
    mask_save();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "删除任务 #%d", id);
    return true;
}

/* ------------------------------------------------------------ 执行序列 */

static void seq_worker(void *arg)
{
    ir_sched_item_t it;
    while (true) {
        if (xQueueReceive(s_queue, &it, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        int remaining = 0;
        for (int i = 0; i < it.step_count; i++) {
            remaining += it.steps[i].repeat;
        }
        printf("[sched] 开始执行任务 #%d：%u 步 / 共 %d 次\n", it.id, it.step_count, remaining);

        for (int s = 0; s < it.step_count; s++) {
            const ir_sched_step_t *st = &it.steps[s];
            ir_frame_t f;
            if (!ir_store_get(st->slot, &f)) {
                printf("[sched]   步骤%d 的记录槽 %u 已不存在，跳过\n", s + 1, st->slot);
                remaining -= st->repeat;
                continue;
            }
            for (int r = 0; r < st->repeat; r++) {
                printf("[sched]   步骤%d/%u 第%d/%u 次 → 槽%u\n", s + 1, it.step_count, r + 1, st->repeat,
                       st->slot);
                ir_core_play(&f, 1);
                remaining--;
                if (remaining > 0 && st->gap_ms > 0) {
                    vTaskDelay(pdMS_TO_TICKS(st->gap_ms));
                }
            }
        }
        printf("[sched] 任务 #%d 执行完毕\n", it.id);
    }
}

/* ------------------------------------------------------------- 调度循环 */

static void sched_task(void *arg)
{
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));

        if (!time_is_valid()) {
            continue;         // 还没校时，跳过（避免用假时间乱触发）
        }
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        uint32_t day = (uint32_t)((now + IR_TZ_OFFSET_SEC) / 86400);
        uint8_t wd = (uint8_t)tm.tm_wday;      // 0 = 周日

        for (int i = 0; i < IR_MAX_SCHEDULES; i++) {
            if (!(s_mask & (1u << i))) {
                continue;
            }
            sched_blob_t b;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            bool ok = blob_read(i, &b);
            xSemaphoreGive(s_lock);
            if (!ok || !b.enabled) {
                continue;
            }
            if (!(b.days & (1u << wd)) || b.hour != tm.tm_hour || b.minute != tm.tm_min || b.last_day == day) {
                continue;
            }

            b.last_day = day;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            blob_write(i, &b);
            xSemaphoreGive(s_lock);

            ir_sched_item_t it;
            memset(&it, 0, sizeof(it));
            it.id = i;
            it.days = b.days;
            it.hour = b.hour;
            it.minute = b.minute;
            it.enabled = b.enabled;
            it.step_count = b.step_count;
            for (int s = 0; s < b.step_count; s++) {
                it.steps[s].slot = b.slot[s];
                it.steps[s].repeat = b.repeat[s];
                it.steps[s].gap_ms = b.gap_ms[s];
            }
            if (xQueueSend(s_queue, &it, 0) != pdTRUE) {
                ESP_LOGW(TAG, "执行队列已满，任务 #%d 丢拍", i);
            } else {
                printf("[sched] %02u:%02u 触发 #%d\n", b.hour, b.minute, i);
            }
        }
    }
}

void ir_sched_start(void)
{
    s_queue = xQueueCreate(4, sizeof(ir_sched_item_t));
    xTaskCreate(seq_worker, "ir_seq", 4096, NULL, 5, NULL);
    xTaskCreate(sched_task, "ir_sched", 4096, NULL, 4, NULL);
}
