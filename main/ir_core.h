#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "ir_types.h"

typedef enum {
    IR_LEARN_IDLE = 0,   // 空闲
    IR_LEARN_ARMED,      // 已进入录制，等待按键
    IR_LEARN_DONE,       // 已捕获到一帧
    IR_LEARN_TIMEOUT,    // 等待超时
} ir_learn_state_t;

/** 初始化 RMT 收发（rx_gpio 必须有效，tx_gpio 为 -1 时只能接收） */
esp_err_t ir_core_init(int rx_gpio, int tx_gpio);

/** 发射通道是否可用 */
bool ir_core_tx_ready(void);

/** 回放一帧原始波形，repeat 为重复次数 */
esp_err_t ir_core_play(const ir_frame_t *f, int repeat);

/** 进入录制状态，timeout_ms 内没有按键就转 IR_LEARN_TIMEOUT */
esp_err_t ir_core_learn_start(uint32_t timeout_ms);

ir_learn_state_t ir_core_learn_state(void);

/** 把捕获到的帧复制出来（仅 DONE 时有效） */
bool ir_core_learn_copy(ir_frame_t *out);

/** 结束一次录制，回到空闲 */
void ir_core_learn_clear(void);
