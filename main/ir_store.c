// 按键记录的 NVS 持久化：一条记录一个 blob，索引常驻内存
//   命名空间 irrec：mask(uint32 位图) + r00..r15 各一条记录

#include "ir_store.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "ir_store";

#define NS_REC     "irrec"
#define KEY_MASK   "mask"
#define BLOB_VER   1

typedef struct __attribute__((packed)) {
    uint8_t  ver;
    uint8_t  rsv;
    uint16_t freq_khz;
    uint16_t count;
    uint16_t rsv2;
    uint32_t updated;
    char     name[IR_NAME_LEN];
    uint16_t dur[IR_MAX_SEGMENTS];
} rec_blob_t;

static uint32_t          s_mask;
static ir_meta_t         s_meta[IR_MAX_RECORDS];
static SemaphoreHandle_t s_lock;

static void slot_key(int slot, char *buf, size_t len)
{
    snprintf(buf, len, "r%02d", slot);
}

static void copy_name(char *dst, const char *src)
{
    memset(dst, 0, IR_NAME_LEN);
    if (src == NULL) {
        return;
    }
    size_t n = strlen(src);
    if (n > IR_NAME_LEN - 1) {
        n = IR_NAME_LEN - 1;
        while (n > 0 && (((uint8_t)src[n]) & 0xC0) == 0x80) {
            n--;    // 回退到 UTF-8 字符边界，避免截断半个汉字
        }
    }
    memcpy(dst, src, n);
}

static bool blob_read(int slot, rec_blob_t *b)
{
    nvs_handle_t h;
    if (nvs_open(NS_REC, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    char key[8];
    slot_key(slot, key, sizeof(key));
    size_t len = sizeof(rec_blob_t);
    esp_err_t err = nvs_get_blob(h, key, b, &len);
    nvs_close(h);
    if (err != ESP_OK || len < sizeof(rec_blob_t) || b->ver != BLOB_VER || b->count > IR_MAX_SEGMENTS) {
        return false;
    }
    b->name[IR_NAME_LEN - 1] = 0;
    return true;
}

static bool blob_write(int slot, const rec_blob_t *b)
{
    nvs_handle_t h;
    if (nvs_open(NS_REC, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    char key[8];
    slot_key(slot, key, sizeof(key));
    esp_err_t err = nvs_set_blob(h, key, b, sizeof(rec_blob_t));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

static void mask_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NS_REC, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u32(h, KEY_MASK, s_mask);
    nvs_commit(h);
    nvs_close(h);
}

static void meta_fill(int slot, const rec_blob_t *b)
{
    uint32_t sum = 0;
    for (uint16_t i = 0; i < b->count && i < IR_MAX_SEGMENTS; i++) {
        sum += b->dur[i];
    }
    s_meta[slot].slot = slot;
    memcpy(s_meta[slot].name, b->name, IR_NAME_LEN);
    s_meta[slot].name[IR_NAME_LEN - 1] = 0;
    s_meta[slot].count = b->count;
    s_meta[slot].freq_khz = b->freq_khz;
    s_meta[slot].ms = sum / 1000;
    s_meta[slot].updated = b->updated;
}

void ir_store_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_mask = 0;
    memset(s_meta, 0, sizeof(s_meta));

    nvs_handle_t h;
    if (nvs_open(NS_REC, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, KEY_MASK, &s_mask);
        nvs_close(h);
    }
    if (s_mask & ~((1u << IR_MAX_RECORDS) - 1)) {
        s_mask = 0;   // 分区被换过/位图损坏，当作空库
    }

    rec_blob_t b;
    int found = 0;
    for (int i = 0; i < IR_MAX_RECORDS; i++) {
        if (!(s_mask & (1u << i))) {
            continue;
        }
        if (!blob_read(i, &b)) {
            s_mask &= ~(1u << i);
            continue;
        }
        meta_fill(i, &b);
        found++;
    }
    ESP_LOGI(TAG, "已载入 %d 条记录", found);
}

int ir_store_count(void)
{
    int n = 0;
    for (int i = 0; i < IR_MAX_RECORDS; i++) {
        if (s_mask & (1u << i)) {
            n++;
        }
    }
    return n;
}

int ir_store_list(ir_meta_t *out, int max)
{
    int n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < IR_MAX_RECORDS && n < max; i++) {
        if (s_mask & (1u << i)) {
            out[n++] = s_meta[i];
        }
    }
    xSemaphoreGive(s_lock);
    return n;
}

bool ir_store_meta(int slot, ir_meta_t *out)
{
    if (slot < 0 || slot >= IR_MAX_RECORDS) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (s_mask & (1u << slot)) != 0;
    if (ok) {
        *out = s_meta[slot];
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool ir_store_get(int slot, ir_frame_t *out)
{
    if (slot < 0 || slot >= IR_MAX_RECORDS || out == NULL) {
        return false;
    }
    rec_blob_t b;
    if (!blob_read(slot, &b)) {
        return false;
    }
    out->freq_khz = b.freq_khz;
    out->count = b.count;
    memcpy(out->dur, b.dur, (size_t)b.count * sizeof(uint16_t));
    return true;
}

int ir_store_save(int slot, const char *name, const ir_frame_t *f)
{
    if (f == NULL || f->count == 0 || f->count > IR_MAX_SEGMENTS) {
        return -1;
    }

    rec_blob_t b;
    memset(&b, 0, sizeof(b));
    b.ver = BLOB_VER;
    b.freq_khz = f->freq_khz ? f->freq_khz : IR_CARRIER_KHZ;
    b.count = f->count;
    b.updated = (uint32_t)time(NULL);
    copy_name(b.name, name);
    memcpy(b.dur, f->dur, (size_t)f->count * sizeof(uint16_t));

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (slot < 0 || slot >= IR_MAX_RECORDS || !(s_mask & (1u << slot))) {
        slot = -1;
        for (int i = 0; i < IR_MAX_RECORDS; i++) {
            if (!(s_mask & (1u << i))) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "记录已满（%d 条）", IR_MAX_RECORDS);
        return -1;
    }
    if (!blob_write(slot, &b)) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "写入失败 slot=%d", slot);
        return -1;
    }
    s_mask |= (1u << slot);
    mask_save();
    meta_fill(slot, &b);
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "已保存 slot=%d name=%s 段数=%u", slot, b.name, b.count);
    return slot;
}

bool ir_store_rename(int slot, const char *name)
{
    if (slot < 0 || slot >= IR_MAX_RECORDS || name == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    rec_blob_t b;
    if (!blob_read(slot, &b)) {
        xSemaphoreGive(s_lock);
        return false;
    }
    copy_name(b.name, name);
    bool ok = blob_write(slot, &b);
    if (ok) {
        meta_fill(slot, &b);
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool ir_store_delete(int slot)
{
    if (slot < 0 || slot >= IR_MAX_RECORDS) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    nvs_handle_t h;
    if (nvs_open(NS_REC, NVS_READWRITE, &h) == ESP_OK) {
        char key[8];
        slot_key(slot, key, sizeof(key));
        nvs_erase_key(h, key);
        nvs_commit(h);
        nvs_close(h);
    }
    s_mask &= ~(1u << slot);
    mask_save();
    memset(&s_meta[slot], 0, sizeof(s_meta[slot]));
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "已删除 slot=%d", slot);
    return true;
}
