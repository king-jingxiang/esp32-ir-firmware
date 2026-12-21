#pragma once

#include <stdint.h>

/** 最多保存的按键记录数（受 24KB NVS 分区限制） */
#define IR_MAX_RECORDS      16
/** 单条记录最多保存的电平段数（偶数下标为载波段 mark，奇数下标为空闲段 space） */
#define IR_MAX_SEGMENTS     200
/** 名称缓冲长度（含结尾 0，按字节） */
#define IR_NAME_LEN         33
/** 最多定时任务条数 */
#define IR_MAX_SCHEDULES    8
/** 一条定时任务最多的步骤数（按顺序执行，用于「先开机、再切模式」这类组合） */
#define IR_MAX_STEPS        6
/** 步骤默认间隔（毫秒）：很多设备待机时第一下只是唤醒，需要隔一秒再发 */
#define IR_STEP_GAP_MS      1000
/** 单步最多重复次数 */
#define IR_STEP_REPEAT_MAX  10
/** 默认载波频率 */
#define IR_CARRIER_KHZ      38
/** 本地时区偏移（秒），必须与 main.c 里的 TZ 字符串一致 */
#define IR_TZ_OFFSET_SEC    (8 * 3600)

/**
 * 一帧红外波形的原始描述。
 * dur[0] 一定是载波段，之后 mark/space 交替；相邻同电平段已在采集时合并。
 */
typedef struct {
    uint16_t freq_khz;
    uint16_t count;
    uint16_t dur[IR_MAX_SEGMENTS];
} ir_frame_t;

/** 记录元信息（列表接口用，不含波形本体） */
typedef struct {
    int      slot;
    char     name[IR_NAME_LEN];
    uint16_t count;
    uint16_t freq_khz;
    uint32_t ms;        // 一帧总时长
    uint32_t updated;
} ir_meta_t;
