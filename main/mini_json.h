/*
 * mini_json.h — 极简 JSON 字段提取（零依赖，替代 cJSON）
 * 适配 ai-note-data 服务响应: 提取字符串/整数字段 + 对象数组迭代
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 在 JSON 文本中定位 "key": 后面值的起始位置（已跳过空白和冒号）。
 * @return 值指针；找不到返回 NULL。值的类型由首字符判断: '"' 字串 / '{' 对象 / '[' 数组 / 数字
 */
const char *mj_find(const char *json, const char *key);

/** 提取字符串字段（处理 \" \\ \/ 转义）。成功返回 true */
bool mj_get_string(const char *json, const char *key, char *out, size_t cap);

/** 提取整数字段。成功返回 true */
bool mj_get_int(const char *json, const char *key, long *out);

/**
 * 迭代对象数组。用法:
 *   const char *p = mj_find(json, "arr");     // 指向 '[' 之后
 *   char obj[512];
 *   while (mj_array_next(&p, obj, sizeof(obj))) { ... obj 内再用 mj_get_xxx ... }
 * 越过结尾 ']' 时返回 false。
 */
bool mj_array_next(const char **cursor, char *obj_buf, size_t cap);

#ifdef __cplusplus
}
#endif
