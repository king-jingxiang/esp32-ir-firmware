// 红外收发核心：RMT 原始波形采集 + 回放
//   收：接收头低电平有效（低 = 有 38kHz 载波），统一转成 mark/space 交替的脉宽序列
//   发：38kHz 载波调制的 RMT 输出，载波段输出高电平
// 不解析具体协议，任意红外协议（NEC / RC5 / 空调长帧）都能录能放。

#include "ir_core.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "sdkconfig.h"

static const char *TAG = "ir_core";

#define RX_DONE_BIT          BIT0
#define RX_SYMBOLS           128      // 128 个 symbol = 256 段，覆盖 200 段上限
#define RX_IDLE_GAP_US       20000    // 电平持续 20ms 不变认定一帧结束
#define RX_GLITCH_US         1        // 毛刺滤波上限：ESP32 的 RMT 滤波器最多约 3.18us
#define DUR_MAX_US           30000    // RMT 单段上限 15 bit（32767us）
#define LEARN_MIN_SEGMENTS   6        // 少于 6 段的波形当噪声（NEC 重复帧只有 3 段）
#define TRAILING_CUT_US      12000    // 结尾超长空闲段（RMT 超时截断）不保留

static rmt_channel_handle_t s_rx;
static rmt_channel_handle_t s_tx;
static rmt_encoder_handle_t s_enc;
static EventGroupHandle_t   s_evt;
static SemaphoreHandle_t    s_lock;      // 保护 s_frame / s_learn
static SemaphoreHandle_t    s_tx_lock;   // 串行化发射，避免定时任务和网页同时发

static rmt_symbol_word_t s_sym[RX_SYMBOLS];
static volatile size_t   s_sym_num;

static ir_frame_t              s_frame;          // 最近一次正常接收的帧
static volatile ir_learn_state_t s_learn = IR_LEARN_IDLE;
static volatile int64_t          s_learn_deadline;
static uint16_t                  s_carrier_khz;

#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_pm_no_sleep;   // 录制 / 发射期间禁止 light sleep
static esp_pm_lock_handle_t s_pm_apb_max;    // 发射期间锁定 APB 80MHz，保证载波时序
static int                  s_pm_ref;        // 引用计数：录制和发射可能同时要求保持唤醒
#endif

/* ------------------------------------------------------------- 睡眠屏蔽 */

// RMT 靠时钟连续采样：睡着会丢边沿（录制残帧）或让发射波形断流，所以这两段时间必须醒着
static void pm_lock_take(void)
{
#if CONFIG_PM_ENABLE
    if (s_pm_no_sleep == NULL) {
        return;
    }
    if (s_pm_ref == 0 && esp_pm_lock_acquire(s_pm_no_sleep) != ESP_OK) {
        return;
    }
    s_pm_ref++;
#endif
}

static void pm_lock_give(void)
{
#if CONFIG_PM_ENABLE
    if (s_pm_ref <= 0) {
        return;
    }
    s_pm_ref--;
    if (s_pm_ref == 0) {
        esp_pm_lock_release(s_pm_no_sleep);
    }
#endif
}

/* ------------------------------------------------------------------ RX */

static bool IRAM_ATTR on_rx_done(rmt_channel_handle_t ch, const rmt_rx_done_event_data_t *edata, void *arg)
{
    BaseType_t woke = pdFALSE;
    s_sym_num = (edata != NULL) ? edata->num_symbols : 0;
    xEventGroupSetBitsFromISR(s_evt, RX_DONE_BIT, &woke);
    return woke == pdTRUE;
}

/**
 * RMT symbol 线性化成 (脉宽, 是否载波) 序列，再整理成 ir_frame_t。
 * 接收头输出低电平有效，所以 level==0 才是红外载波。
 */
static size_t normalize(const rmt_symbol_word_t *sym, size_t n, ir_frame_t *out)
{
    uint16_t dur[IR_MAX_SEGMENTS * 2];
    uint8_t  mark[IR_MAX_SEGMENTS * 2];
    size_t   k = 0;

    for (size_t i = 0; i < n && k < sizeof(dur) / sizeof(dur[0]); i++) {
        for (int half = 0; half < 2; half++) {
            uint16_t d  = half ? sym[i].duration1 : sym[i].duration0;
            uint8_t  lv = half ? sym[i].level1 : sym[i].level0;
            if (d == 0) {
                continue;
            }
            uint8_t m = (lv == 0) ? 1 : 0;
            if (k > 0 && mark[k - 1] == m && (uint32_t)dur[k - 1] + d < DUR_MAX_US) {
                dur[k - 1] = (uint16_t)(dur[k - 1] + d);   // 合并被 symbol 边界切开的同电平段
                continue;
            }
            dur[k] = d;
            mark[k] = m;
            k++;
        }
    }

    // 掐掉开头/结尾的空闲段
    size_t s = 0;
    while (s < k && mark[s] == 0) {
        s++;
    }
    while (k > s && mark[k - 1] == 0) {
        if (dur[k - 1] < TRAILING_CUT_US) {
            break;          // 正常收尾的短空闲要留下，它是最后一个 bit 的一部分
        }
        k--;
    }
    if (k <= s) {
        return 0;
    }

    size_t cnt = k - s;
    if (cnt > IR_MAX_SEGMENTS) {
        cnt = IR_MAX_SEGMENTS;
    }
    if (cnt < LEARN_MIN_SEGMENTS) {
        return 0;
    }

    out->freq_khz = IR_CARRIER_KHZ;
    out->count = (uint16_t)cnt;
    for (size_t i = 0; i < cnt; i++) {
        uint32_t v = dur[s + i];
        out->dur[i] = (uint16_t)(v > DUR_MAX_US ? DUR_MAX_US : v);
    }
    return cnt;
}

static void rx_task(void *arg)
{
    rmt_receive_config_t rrc = {
        .signal_range_min_ns = RX_GLITCH_US * 1000,
        .signal_range_max_ns = RX_IDLE_GAP_US * 1000,
    };
    rmt_receive(s_rx, s_sym, sizeof(s_sym), &rrc);

    uint32_t seq = 0;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(s_evt, RX_DONE_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(200));
        if (bits & RX_DONE_BIT) {
            size_t n = s_sym_num;
            if (n > 0) {
                ir_frame_t tmp;
                memset(&tmp, 0, sizeof(tmp));
                size_t cnt = normalize(s_sym, n, &tmp);
                if (cnt > 0) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_frame = tmp;
                    bool learned = (s_learn == IR_LEARN_ARMED);
                    if (learned) {
                        s_learn = IR_LEARN_DONE;
                    }
                    xSemaphoreGive(s_lock);
                    if (learned) {
                        printf("[ir] 录制到 %u 段波形\n", (unsigned)cnt);
                        pm_lock_give();          // 录制结束，恢复空闲省电
                    }
                    printf("[ir] RX #%u %u 段\n", (unsigned)++seq, (unsigned)cnt);
                }
            }
            rmt_receive(s_rx, s_sym, sizeof(s_sym), &rrc);   // 缓冲区满/帧结束后必须重新挂接收
        }

        if (s_learn == IR_LEARN_ARMED && esp_timer_get_time() > s_learn_deadline) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            bool timed_out = (s_learn == IR_LEARN_ARMED);
            if (timed_out) {
                s_learn = IR_LEARN_TIMEOUT;
            }
            xSemaphoreGive(s_lock);
            if (timed_out) {
                printf("[ir] 录制超时\n");
                pm_lock_give();              // 录制结束，恢复空闲省电
            }
        }
    }
}

/* ------------------------------------------------------------------ TX */

static esp_err_t apply_carrier(uint16_t freq_khz)
{
    if (s_carrier_khz == freq_khz) {
        return ESP_OK;
    }
    rmt_carrier_config_t cc = {
        .frequency_hz = (uint32_t)freq_khz * 1000,
        .duty_cycle = 0.33f,
        .flags.polarity_active_low = 0,
    };
    esp_err_t err = rmt_apply_carrier(s_tx, &cc);
    if (err == ESP_OK) {
        s_carrier_khz = freq_khz;
    }
    return err;
}

esp_err_t ir_core_play(const ir_frame_t *f, int repeat)
{
    if (s_tx == NULL || s_enc == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (f == NULL || f->count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (repeat < 1) {
        repeat = 1;
    }
    if (repeat > 10) {
        repeat = 10;
    }

    rmt_symbol_word_t sym[IR_MAX_SEGMENTS / 2 + 1];
    size_t k = 0;
    for (size_t i = 0; i < f->count; i += 2) {
        sym[k].level0 = 1;                       // 载波段拉高，由 carrier 调制
        sym[k].duration0 = f->dur[i];
        if (i + 1 < f->count) {
            sym[k].level1 = 0;
            sym[k].duration1 = f->dur[i + 1];
        } else {
            sym[k].level1 = 0;
            sym[k].duration1 = 0;                // 奇数段收尾：该 symbol 到此结束
        }
        k++;
    }

    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    pm_lock_take();
#if CONFIG_PM_ENABLE
    if (s_pm_apb_max != NULL) {
        esp_pm_lock_acquire(s_pm_apb_max);
    }
#endif
    esp_err_t err = apply_carrier(f->freq_khz ? f->freq_khz : IR_CARRIER_KHZ);

    rmt_transmit_config_t tc = { .loop_count = 0 };
    esp_err_t last = err;
    for (int r = 0; err == ESP_OK && r < repeat; r++) {
        last = rmt_transmit(s_tx, s_enc, sym, k * sizeof(rmt_symbol_word_t), &tc);
        if (last != ESP_OK) {
            break;
        }
        last = rmt_tx_wait_all_done(s_tx, 2000);
        if (last != ESP_OK) {
            break;
        }
        if (r > 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    // 接收头要等 20ms 空闲才判定帧结束，留一点余量再放开睡眠，回环自检才收得全
    vTaskDelay(pdMS_TO_TICKS(30));
#if CONFIG_PM_ENABLE
    if (s_pm_apb_max != NULL) {
        esp_pm_lock_release(s_pm_apb_max);
    }
#endif
    pm_lock_give();
    xSemaphoreGive(s_tx_lock);

    if (last != ESP_OK) {
        ESP_LOGE(TAG, "发射失败: %s", esp_err_to_name(last));
    }
    return last;
}

/* --------------------------------------------------------------- 录制 */

esp_err_t ir_core_learn_start(uint32_t timeout_ms)
{
    if (s_rx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_learn = IR_LEARN_ARMED;
    s_learn_deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    xSemaphoreGive(s_lock);
    pm_lock_take();                  // 录制窗口内保持唤醒，RMT 才能连续采样
    printf("[ir] 开始录制，%u 秒内按键\n", (unsigned)(timeout_ms / 1000));
    return ESP_OK;
}

ir_learn_state_t ir_core_learn_state(void)
{
    return s_learn;
}

bool ir_core_learn_copy(ir_frame_t *out)
{
    if (out == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (s_learn == IR_LEARN_DONE);
    if (ok) {
        *out = s_frame;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

void ir_core_learn_clear(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_learn = IR_LEARN_IDLE;
    xSemaphoreGive(s_lock);
    pm_lock_give();
}

/* ---------------------------------------------------------------- init */

esp_err_t ir_core_init(int rx_gpio, int tx_gpio)
{
    if (rx_gpio < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    s_lock = xSemaphoreCreateMutex();
    s_tx_lock = xSemaphoreCreateMutex();
    s_evt = xEventGroupCreate();
    if (s_lock == NULL || s_tx_lock == NULL || s_evt == NULL) {
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_PM_ENABLE
    esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "ir_busy", &s_pm_no_sleep);
    esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "ir_tx", &s_pm_apb_max);
#endif

    rmt_rx_channel_config_t rc = {
        .gpio_num = rx_gpio,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 1000000,          // 1 tick = 1us
        .mem_block_symbols = RX_SYMBOLS,
    };
    esp_err_t err = rmt_new_rx_channel(&rc, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "接收通道创建失败: %s", esp_err_to_name(err));
        return err;
    }
    rmt_rx_event_callbacks_t cbs = { .on_recv_done = on_rx_done };
    rmt_rx_register_event_callbacks(s_rx, &cbs, NULL);
    rmt_enable(s_rx);

    if (tx_gpio >= 0) {
        rmt_tx_channel_config_t tc = {
            .gpio_num = tx_gpio,
            .clk_src = RMT_CLK_SRC_DEFAULT,
            .resolution_hz = 1000000,
            .mem_block_symbols = 64,
            .trans_queue_depth = 4,
        };
        rmt_copy_encoder_config_t ec = {};
        if (rmt_new_tx_channel(&tc, &s_tx) == ESP_OK &&
            rmt_new_copy_encoder(&ec, &s_enc) == ESP_OK &&
            rmt_enable(s_tx) == ESP_OK) {
            apply_carrier(IR_CARRIER_KHZ);
            ESP_LOGI(TAG, "发射通道就绪 GPIO%d", tx_gpio);
        } else {
            ESP_LOGE(TAG, "发射通道创建失败，只能接收");
            s_tx = NULL;
            s_enc = NULL;
        }
    } else {
        ESP_LOGW(TAG, "没有发射脚，只能接收");
    }

    xTaskCreate(rx_task, "ir_rx", 4096, NULL, 10, NULL);
    printf("[ir] 就绪 RX=GPIO%d TX=GPIO%d\n", rx_gpio, tx_gpio);
    return ESP_OK;
}

bool ir_core_tx_ready(void)
{
    return s_tx != NULL;
}
