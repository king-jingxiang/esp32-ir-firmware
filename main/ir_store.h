#pragma once

#include <stdbool.h>

#include "ir_types.h"

/** 从 NVS 读回记录索引 */
void ir_store_init(void);

int  ir_store_count(void);

/** 填充元信息列表，返回条数 */
int  ir_store_list(ir_meta_t *out, int max);

bool ir_store_meta(int slot, ir_meta_t *out);

/** 读出一条记录的完整波形 */
bool ir_store_get(int slot, ir_frame_t *out);

/** slot < 0 表示新建（取最小空闲槽位）；返回实际槽位，-1 表示失败 */
int  ir_store_save(int slot, const char *name, const ir_frame_t *f);

bool ir_store_rename(int slot, const char *name);

bool ir_store_delete(int slot);
