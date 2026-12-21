#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ir_types.h"

/** 定时任务里的一个步骤：播放某条记录 N 次，每次之间等待 gap_ms */
typedef struct {
    uint8_t  slot;      // 按键记录槽位
    uint8_t  repeat;    // 重复次数 1~10
    uint16_t gap_ms;    // 本次执行后等待多久再做下一次（也会作为进入下一步前的等待）
} ir_sched_step_t;

/** 一条定时任务：到点后按顺序执行 steps */
typedef struct {
    int     id;         // -1 表示新建
    uint8_t days;       // bit0=周日 ... bit6=周六，0x7F = 每天
    uint8_t hour;       // 0-23
    uint8_t minute;     // 0-59
    uint8_t enabled;
    uint8_t step_count; // 1~IR_MAX_STEPS
    ir_sched_step_t steps[IR_MAX_STEPS];
} ir_sched_item_t;

void ir_sched_init(void);

/** 起调度任务（15 秒轮询一次）与执行队列 */
void ir_sched_start(void);

int  ir_sched_list(ir_sched_item_t *out, int max);

/** id < 0 新建；返回任务 id，-1 表示失败 */
int  ir_sched_save(const ir_sched_item_t *in);

bool ir_sched_delete(int id);
