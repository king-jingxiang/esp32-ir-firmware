// IR 引脚标定：首次上电（NVS 里没有记录）时自动跑一遍，结果存 NVS
// 阶段一：候选脚全配上拉输入，轮询找"按遥控器时跳变"的脚 → RX
// 阶段二：逐个候选脚发 38kHz 载波，用刚找到的 RX 自收 → TX
// 自收失败则进入人工确认（手机摄像头看红外管是否闪）

#include "ir_probe.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "driver/gpio.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdkconfig.h"

#define NVS_NS   "ircfg"

/* 排除：6~11（SPI flash）、1/3（UART0）、34~39（仅输入、无内部上拉）、0/2（strapping） */
static const int kCand[] = { 4, 5, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33 };
#define CAN_N (sizeof(kCand) / sizeof(kCand[0]))

#define SAMPLE_PERIOD_US 100
#define RX_DONE_BIT      BIT0

typedef struct {
    uint32_t edges;
    uint32_t low_samples;
    uint32_t total;
    int last_level;
} scan_stat_t;

static rmt_channel_handle_t s_rx_ch;
static EventGroupHandle_t   s_rx_evt;
static volatile size_t      s_rx_symbols;
static rmt_symbol_word_t    s_rx_buf[64];

/* ---------------------------------------------------------------- NVS */

bool ir_pins_load(ir_pins_t *p)
{
    p->rx = CONFIG_IR_RX_GPIO;
    p->tx = CONFIG_IR_TX_GPIO;
    if (p->rx >= 0 && p->tx >= 0) {
        return true;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    int8_t rx = -1, tx = -1;
    bool ok = (nvs_get_i8(h, "rx", &rx) == ESP_OK) && (nvs_get_i8(h, "tx", &tx) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        return false;
    }
    p->rx = rx;
    p->tx = tx;
    return true;
}

void ir_pins_save(const ir_pins_t *p)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i8(h, "rx", (int8_t)p->rx);
    nvs_set_i8(h, "tx", (int8_t)p->tx);
    nvs_commit(h);
    nvs_close(h);
}

/* ------------------------------------------------------ 串口按行读取 */

/// 从 UART0 读一行（带超时，超时返回 false）
static bool read_line(char *buf, size_t len, uint32_t timeout_ms)
{
    size_t n = 0;
    int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < end) {
        uint8_t ch;
        if (uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(50)) != 1) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (n > 0) {
                buf[n] = 0;
                return true;
            }
            continue;
        }
        if (n + 1 < len) {
            buf[n++] = (char)ch;
        }
    }
    return false;
}

/* ---------------------------------------------------------- 阶段一 RX */

static bool IRAM_ATTR rx_done_cb(rmt_channel_handle_t ch, const rmt_rx_done_event_data_t *edata, void *arg)
{
    BaseType_t woke = pdFALSE;
    s_rx_symbols = (edata != NULL) ? edata->num_symbols : 0;
    xEventGroupSetBitsFromISR(s_rx_evt, RX_DONE_BIT, &woke);
    return woke == pdTRUE;
}

static void pins_to_input(void)
{
    for (size_t i = 0; i < CAN_N; i++) {
        gpio_reset_pin((gpio_num_t)kCand[i]);
        gpio_set_direction((gpio_num_t)kCand[i], GPIO_MODE_INPUT);
        gpio_set_pull_mode((gpio_num_t)kCand[i], GPIO_PULLUP_ONLY);
    }
}

static void scan_window(uint32_t ms, scan_stat_t st[CAN_N])
{
    memset(st, 0, sizeof(scan_stat_t) * CAN_N);
    for (size_t i = 0; i < CAN_N; i++) {
        st[i].last_level = gpio_get_level((gpio_num_t)kCand[i]);
    }

    int64_t end = esp_timer_get_time() + (int64_t)ms * 1000;
    while (esp_timer_get_time() < end) {
        int64_t t0 = esp_timer_get_time();
        for (size_t i = 0; i < CAN_N; i++) {
            int lv = gpio_get_level((gpio_num_t)kCand[i]);
            if (lv != st[i].last_level) {
                st[i].edges++;
                st[i].last_level = lv;
            }
            if (lv == 0) {
                st[i].low_samples++;
            }
            st[i].total++;
        }
        while (esp_timer_get_time() - t0 < SAMPLE_PERIOD_US) {
        }
    }
}

/// 返回最活跃的引脚下标，-1 表示没有明显活动
static int pick_active(const scan_stat_t st[CAN_N])
{
    int best = -1;
    uint32_t best_edges = 0;
    for (size_t i = 0; i < CAN_N; i++) {
        if (st[i].edges > best_edges) {
            best_edges = st[i].edges;
            best = (int)i;
        }
    }
    // 一帧 NEC 有 60+ 次跳变；阈值取 8 容忍弱信号
    return best_edges < 8 ? -1 : best;
}

static int find_rx(void)
{
    printf("\n==============================================\n");
    printf(" 阶段一：寻找 IR 接收脚\n");
    printf("==============================================\n");
    printf(">>> 请把遥控器对准模块，反复按键（每秒 1~2 下）\n\n");

    pins_to_input();
    vTaskDelay(pdMS_TO_TICKS(50));

    scan_stat_t st[CAN_N];
    scan_window(200, st);

    for (int round = 1;; round++) {
        scan_window(1000, st);
        int best = pick_active(st);
        int shown = 0;
        for (size_t i = 0; i < CAN_N && shown < 3; i++) {
            if (st[i].edges == 0) {
                continue;
            }
            if (shown == 0) {
                printf("  %3ds |", round);
            }
            printf(" GPIO%d:e=%u", kCand[i], (unsigned)st[i].edges);
            shown++;
        }
        if (shown == 0) {
            if (round % 5 == 0) {
                printf("  %3ds | 等待按键 ...\n", round);
            }
        } else {
            printf("\n");
        }

        if (best >= 0) {
            scan_window(1000, st);        // 二次确认，避免噪声误判
            if (pick_active(st) == best) {
                printf("\n  ✔ 确认接收脚 = GPIO%d\n", kCand[best]);
                return kCand[best];
            }
            printf("  … 只跳了一次，继续观察\n");
        }
    }
}

/* ---------------------------------------------------------- 阶段二 TX */

static rmt_channel_handle_t tx_open(int pin, rmt_encoder_handle_t *enc_out)
{
    rmt_channel_handle_t tx = NULL;
    rmt_tx_channel_config_t tc = {
        .gpio_num = pin,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 1000000,
        .mem_block_symbols = 64,
        .trans_queue_depth = 2,
    };
    if (rmt_new_tx_channel(&tc, &tx) != ESP_OK) {
        return NULL;
    }
    rmt_carrier_config_t cc = {
        .frequency_hz = 38000,
        .duty_cycle = 0.33f,
        .flags.polarity_active_low = 0,
    };
    if (rmt_apply_carrier(tx, &cc) != ESP_OK) {
        rmt_del_channel(tx);
        return NULL;
    }
    rmt_copy_encoder_config_t ec = {};
    if (rmt_new_copy_encoder(&ec, enc_out) != ESP_OK) {
        rmt_del_channel(tx);
        return NULL;
    }
    if (rmt_enable(tx) != ESP_OK) {
        rmt_del_encoder(*enc_out);
        rmt_del_channel(tx);
        return NULL;
    }
    return tx;
}

static void tx_close(rmt_channel_handle_t tx, rmt_encoder_handle_t enc)
{
    if (tx) {
        rmt_disable(tx);
        rmt_del_channel(tx);
    }
    if (enc) {
        rmt_del_encoder(enc);
    }
}

/// 一帧 9ms+4.5ms 头的测试波形，用于自收/肉眼确认
static size_t build_probe_frame(rmt_symbol_word_t *sym)
{
    size_t k = 0;
    sym[k].level0 = 1; sym[k].duration0 = 9000;
    sym[k].level1 = 0; sym[k].duration1 = 4500;
    k++;
    for (int b = 0; b < 32; b++) {
        sym[k].level0 = 1;
        sym[k].duration0 = 560;
        sym[k].level1 = 0;
        sym[k].duration1 = (b & 1) ? 1690 : 560;
        k++;
    }
    return k;
}

static int tx_probe_once(int pin)
{
    rmt_encoder_handle_t enc = NULL;
    rmt_channel_handle_t tx = tx_open(pin, &enc);
    if (!tx) {
        return 0;
    }

    rmt_symbol_word_t sym[40];
    size_t n = build_probe_frame(sym);

    xEventGroupClearBits(s_rx_evt, RX_DONE_BIT);
    s_rx_symbols = 0;
    rmt_disable(s_rx_ch);
    rmt_enable(s_rx_ch);

    rmt_receive_config_t rrc = {
        .signal_range_min_ns = 1000,
        .signal_range_max_ns = 30000000,
    };
    rmt_receive(s_rx_ch, s_rx_buf, sizeof(s_rx_buf), &rrc);

    rmt_transmit_config_t tc = { .loop_count = 0 };
    if (rmt_transmit(tx, enc, sym, n * sizeof(rmt_symbol_word_t), &tc) == ESP_OK) {
        rmt_tx_wait_all_done(tx, 500);
    }

    EventBits_t bits = xEventGroupWaitBits(s_rx_evt, RX_DONE_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(800));
    int got = (bits & RX_DONE_BIT) ? (int)s_rx_symbols : -1;

    tx_close(tx, enc);
    return got;
}

static void tx_blink(int pin, uint32_t ms)
{
    rmt_encoder_handle_t enc = NULL;
    rmt_channel_handle_t tx = tx_open(pin, &enc);
    if (!tx) {
        return;
    }
    rmt_symbol_word_t sym[40];
    size_t n = build_probe_frame(sym);
    rmt_transmit_config_t tc = { .loop_count = 0 };

    int64_t end = esp_timer_get_time() + (int64_t)ms * 1000;
    while (esp_timer_get_time() < end) {
        if (rmt_transmit(tx, enc, sym, n * sizeof(rmt_symbol_word_t), &tc) != ESP_OK) {
            break;
        }
        rmt_tx_wait_all_done(tx, 200);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    tx_close(tx, enc);
}

static int find_tx(int rx_pin)
{
    printf("\n==============================================\n");
    printf(" 阶段二：寻找 IR 发射脚（用 GPIO%d 自收）\n", rx_pin);
    printf("==============================================\n\n");

    rmt_rx_channel_config_t rc = {
        .gpio_num = rx_pin,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 1000000,
        .mem_block_symbols = 64,
    };
    s_rx_evt = xEventGroupCreate();
    if (s_rx_evt == NULL || rmt_new_rx_channel(&rc, &s_rx_ch) != ESP_OK) {
        printf("  ✘ 接收通道创建失败\n");
        return -1;
    }
    rmt_rx_event_callbacks_t cbs = { .on_recv_done = rx_done_cb };
    rmt_rx_register_event_callbacks(s_rx_ch, &cbs, NULL);
    rmt_enable(s_rx_ch);

    int found = -1;
    for (size_t i = 0; i < CAN_N && found < 0; i++) {
        int pin = kCand[i];
        if (pin == rx_pin) {
            continue;
        }
        printf("  测试 GPIO%-2d ... ", pin);
        fflush(stdout);

        int best = 0;
        for (int attempt = 0; attempt < 3 && best < 5; attempt++) {
            int got = tx_probe_once(pin);
            if (got > best) {
                best = got;
            }
            vTaskDelay(pdMS_TO_TICKS(80));
        }
        if (best >= 5) {
            printf("命中！自收到 %d 段波形\n", best);
            found = pin;
        } else {
            printf("无\n");
        }
    }

    if (found < 0) {
        printf("\n  自动自收没命中，转人工确认。\n");
        printf("  把手机相机对准红外发射管，逐个测试时看画面里有没有紫白色闪烁。\n\n");
        for (size_t i = 0; i < CAN_N; i++) {
            int pin = kCand[i];
            if (pin == rx_pin) {
                continue;
            }
            printf("  >>> 正在用 GPIO%-2d 发送 38kHz 载波，看到闪烁了吗？[y/N]: ", pin);
            fflush(stdout);
            tx_blink(pin, 1500);

            char line[16] = { 0 };
            if (read_line(line, sizeof(line), 3000) && (line[0] == 'y' || line[0] == 'Y')) {
                found = pin;
                break;
            }
        }
    }

    rmt_disable(s_rx_ch);
    rmt_del_channel(s_rx_ch);
    s_rx_ch = NULL;
    vEventGroupDelete(s_rx_evt);
    s_rx_evt = NULL;
    return found;
}

/* ---------------------------------------------------------------- 入口 */

void ir_pins_run(ir_pins_t *p)
{
    int rx = find_rx();
    if (rx < 0) {
        p->rx = -1;
        p->tx = -1;
        return;
    }
    int tx = find_tx(rx);

    printf("\n==============================================\n");
    if (tx >= 0) {
        printf(" 标定结果：IR_RX = GPIO%d，IR_TX = GPIO%d\n", rx, tx);
        printf(" 已写入 NVS，重启后直接生效\n");
    } else {
        printf(" 标定结果：IR_RX = GPIO%d，IR_TX = 未确定\n", rx);
    }
    printf("==============================================\n\n");

    p->rx = rx;
    p->tx = tx;
    if (tx >= 0) {
        ir_pins_save(p);
    }
}
