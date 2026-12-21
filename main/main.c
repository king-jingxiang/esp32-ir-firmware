// ir-console 固件入口：WiFi + HTTP 服务 + 红外录制/回放 + 定时任务
//   串口命令保留：status / wifi <ssid> <pass> / list / play <slot> / del <slot> / cal / reboot

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_chip_info.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "app.h"
#include "ir_core.h"
#include "ir_probe.h"
#include "ir_sched.h"
#include "ir_store.h"
#include "ir_types.h"
#include "web_server.h"
#include "wifi_mgr.h"

static esp_timer_handle_t s_restart_timer;

// ESP32 UART0 的默认 RX 脚；换了控制台串口就要跟着改
#define CONSOLE_RX_GPIO ((gpio_num_t)3)

static void restart_cb(void *arg)
{
    esp_restart();
}

void app_restart_soon(int delay_ms)
{
    if (s_restart_timer == NULL) {
        esp_timer_create_args_t ta = {
            .callback = restart_cb,
            .name = "restart",
        };
        if (esp_timer_create(&ta, &s_restart_timer) != ESP_OK) {
            esp_restart();
            return;
        }
    }
    esp_timer_stop(s_restart_timer);
    esp_timer_start_once(s_restart_timer, (uint64_t)delay_ms * 1000);
}

/* -------------------------------------------------------------- 串口命令 */

static void cmd_status(void)
{
    time_t now = time(NULL);
    char nowstr[32] = "-";
    if (time_is_valid()) {
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(nowstr, sizeof(nowstr), "%Y-%m-%d %H:%M:%S", &tm);
    }
    ir_pins_t pins = { -1, -1 };
    ir_pins_load(&pins);

    printf("WiFi  : %s（%s）RSSI=%d\n", wifi_mgr_ssid()[0] ? wifi_mgr_ssid() : "未配置",
           wifi_mgr_state_str(), wifi_mgr_online() ? wifi_mgr_rssi() : 0);
    printf("IP    : %s（热点 %s）\n", wifi_mgr_ip(), wifi_mgr_ap_ssid());
    printf("时间  : %s\n", nowstr);
    printf("IR    : RX=GPIO%d TX=GPIO%d%s\n", pins.rx, pins.tx, ir_core_tx_ready() ? "" : "（无发射）");
    printf("记录  : %d / %d 条\n", ir_store_count(), IR_MAX_RECORDS);
    printf("功耗  : %s\n",
           CONFIG_IR_LIGHT_SLEEP ? "WiFi modem sleep + 自动 light sleep" : "WiFi modem sleep（未开 light sleep）");
    printf("堆    : %u 字节空闲\n", (unsigned)esp_get_free_heap_size());
}

static void cmd_list(void)
{
    ir_meta_t list[IR_MAX_RECORDS];
    int n = ir_store_list(list, IR_MAX_RECORDS);
    if (n == 0) {
        printf("还没有录制任何按键\n");
        return;
    }
    for (int i = 0; i < n; i++) {
        printf("  [%2d] %-20s %3u 段 %4lu ms\n", list[i].slot, list[i].name, list[i].count,
               (unsigned long)list[i].ms);
    }
}

static void cmd_sched(void)
{
    ir_sched_item_t list[IR_MAX_SCHEDULES];
    int n = ir_sched_list(list, IR_MAX_SCHEDULES);
    if (n == 0) {
        printf("没有定时任务\n");
        return;
    }
    for (int i = 0; i < n; i++) {
        printf("  #%d %02u:%02u days=0x%02X %s 步骤=%u\n", list[i].id, list[i].hour, list[i].minute,
               list[i].days, list[i].enabled ? "启用" : "停用", list[i].step_count);
        for (int s = 0; s < list[i].step_count; s++) {
            ir_meta_t m;
            const char *nm = ir_store_meta(list[i].steps[s].slot, &m) ? m.name : "(已删除)";
            printf("      %d) %s ×%u 间隔%ums\n", s + 1, nm, list[i].steps[s].repeat,
                   list[i].steps[s].gap_ms);
        }
    }
}

static void handle_cmd(char *line)
{
    if (strncmp(line, "wifi ", 5) == 0) {
        char *p = line + 5;
        while (*p == ' ') {
            p++;
        }
        char *sp = strchr(p, ' ');
        if (sp == NULL) {
            printf("用法: wifi <ssid> <password>\n");
            return;
        }
        *sp = 0;
        wifi_mgr_set_creds(p, sp + 1);
    } else if (strcmp(line, "status") == 0) {
        cmd_status();
    } else if (strcmp(line, "list") == 0) {
        cmd_list();
    } else if (strcmp(line, "sched") == 0) {
        cmd_sched();
    } else if (strncmp(line, "play ", 5) == 0) {
        int slot = atoi(line + 5);
        ir_frame_t f;
        if (!ir_store_get(slot, &f)) {
            printf("没有槽位 %d 的记录\n", slot);
        } else if (ir_core_play(&f, 1) == ESP_OK) {
            printf("已回放槽位 %d\n", slot);
        } else {
            printf("回放失败（发射脚没标定出来？）\n");
        }
    } else if (strncmp(line, "del ", 4) == 0) {
        int slot = atoi(line + 4);
        if (ir_store_delete(slot)) {
            printf("已删除槽位 %d\n", slot);
        } else {
            printf("删除失败\n");
        }
    } else if (strcmp(line, "cal") == 0) {
        ir_pins_t pins;
        ir_pins_run(&pins);
        printf("标定结束，2 秒后重启…\n");
        app_restart_soon(2000);
    } else if (strcmp(line, "reboot") == 0) {
        esp_restart();
    } else {
        printf("命令: status | list | sched | play <slot> | del <slot> | wifi <ssid> <pass> | cal | reboot\n");
    }
}

static void console_task(void *arg)
{
    static char line[160];
    size_t len = 0;

    while (true) {
        uint8_t ch;
        if (uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(200)) != 1) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (len > 0) {
                line[len] = 0;
                handle_cmd(line);
                len = 0;
            }
        } else if (ch >= 0x20 && len + 1 < sizeof(line)) {
            line[len++] = (char)ch;
        }
    }
}

/* ------------------------------------------------------------ 电源管理 */

/**
 * 定时发红外只要求「时间准」，所以空闲时让 CPU 降频并进 light sleep：
 *   - Wi-Fi 用 modem sleep，按 DTIM 唤醒收包，板子仍保持在线、页面随时能打开；
 *   - 必须放在 esp_wifi_start 之前调用，Wi-Fi 才会按新的功耗配置工作；
 *   - 录制 / 发射期间不能睡，由 ir_core.c 持 ESP_PM_NO_LIGHT_SLEEP 锁屏蔽。
 */
static void pm_setup(void)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm = {
        .max_freq_mhz = 160,
        .min_freq_mhz = 40,
        .light_sleep_enable = CONFIG_IR_LIGHT_SLEEP,
    };
    esp_err_t err = esp_pm_configure(&pm);
    if (err != ESP_OK) {
        printf("[pm] 电源管理配置失败：%s（保持全速运行）\n", esp_err_to_name(err));
        return;
    }
#if CONFIG_IR_LIGHT_SLEEP
    // light sleep 时 UART 收不到数据，用 RX 脚电平唤醒；唤醒瞬间那个字符可能丢
    gpio_wakeup_enable(CONSOLE_RX_GPIO, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
#endif
    printf("[pm] 电源管理已开启：160/40MHz%s\n",
           CONFIG_IR_LIGHT_SLEEP ? " + 自动 light sleep" : "（仅降频）");
#endif
}

/* ---------------------------------------------------------------- 入口 */

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    setenv("TZ", "CST-8", 1);
    tzset();

    // 控制台已经装过 UART 驱动时这里会返回错误，忽略即可
    uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0);

    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    printf("\n\n####################################################\n");
    printf("#  ESP32 红外控制台（WiFi + HTTP + 定时任务）       #\n");
    printf("####################################################\n");
    printf(" 芯片 : ESP32 rev%d, %d 核\n", ci.revision, ci.cores);
    printf(" MAC  : %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf(" Flash: %s\n\n", CONFIG_ESPTOOLPY_FLASHSIZE);

    ir_pins_t pins;
    if (!ir_pins_load(&pins) || pins.rx < 0) {
        printf("[ir] 还没有引脚配置，进入标定流程（把遥控器对准模块按键）\n");
        ir_pins_run(&pins);
    }
    if (pins.rx >= 0) {
        if (ir_core_init(pins.rx, pins.tx) != ESP_OK) {
            printf("[ir] 初始化失败，红外功能不可用；串口输入 cal 重新标定\n");
        }
    } else {
        printf("[ir] 接收脚未确定，红外功能不可用；串口输入 cal 重新标定\n");
    }

    ir_store_init();
    ir_sched_init();

    pm_setup();
    wifi_mgr_init();
    web_server_start();
    ir_sched_start();

    xTaskCreate(console_task, "console", 4096, NULL, 3, NULL);

    printf("[sys] 就绪。连上 WiFi 后用浏览器访问板子 IP，或串口输入 status 查看\n");
}
