#pragma once

#include <stdbool.h>

typedef struct {
    int rx;   // IR 接收脚，-1 表示未确定
    int tx;   // IR 发射脚，-1 表示未确定
} ir_pins_t;

/** 从 NVS 读已标定的引脚；返回 false 表示还没标定过 */
bool ir_pins_load(ir_pins_t *p);

/** 交互式标定：按遥控器找接收脚，自收/人工确认找发射脚 */
void ir_pins_run(ir_pins_t *p);

void ir_pins_save(const ir_pins_t *p);
