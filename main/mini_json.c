/*
 * mini_json.c — 极简 JSON 字段提取实现
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include "mini_json.h"

static const char *skip_ws(const char *p)
{
    while (p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

/* key 之前应是对象边界({ 或 ,), 防止匹配到值字符串里的 "key" 字样 */
static bool at_token_start(const char *json, const char *keypos)
{
    if (keypos == json) return true;
    const char *p = keypos - 1;
    while (p >= json && isspace((unsigned char)*p)) p--;
    return (p >= json) && (*p == '{' || *p == ',');
}

const char *mj_find(const char *json, const char *key)
{
    if (!json || !key) return NULL;

    char pat[64];
    if (snprintf(pat, sizeof(pat), "\"%s\"", key) >= (int)sizeof(pat)) return NULL;
    size_t pat_len = strlen(pat);

    const char *p = strstr(json, pat);
    while (p) {
        const char *v = skip_ws(p + pat_len);
        if (*v == ':' && at_token_start(json, p)) {
            return skip_ws(v + 1);
        }
        p = strstr(p + 1, pat);
    }
    return NULL;
}

bool mj_get_string(const char *json, const char *key, char *out, size_t cap)
{
    const char *v = mj_find(json, key);
    if (!v || *v != '"') return false;

    v++;
    size_t n = 0;
    while (*v && *v != '"') {
        char c = *v;
        if (c == '\\' && v[1]) {          /* 简化转义: \" -> ", \\ -> \, \/ -> / */
            char nxt = v[1];
            if (nxt == '"' || nxt == '\\' || nxt == '/') { c = nxt; v++; }
            else if (nxt == 'n') { c = '\n'; v++; }
            else if (nxt == 't') { c = '\t'; v++; }
        }
        if (n + 1 < cap) out[n++] = c;
        else break;                        /* 截断 */
        v++;
    }
    out[n] = 0;
    return n > 0 || *v == '"';
}

bool mj_get_int(const char *json, const char *key, long *out)
{
    const char *v = mj_find(json, key);
    if (!v) return false;
    char *end = NULL;
    long val = strtol(v, &end, 10);
    if (end == v) return false;            // 没解析出数字
    *out = val;
    return true;
}

bool mj_array_next(const char **cursor, char *obj_buf, size_t cap)
{
    const char *p = skip_ws(*cursor);
    if (!p || *p == 0 || *p == ']') return false;

    if (*p == ',') { p = skip_ws(p + 1); if (*p == ']' || *p == 0) return false; }
    if (*p != '{')  return false;          // 仅支持对象数组的迭代

    int depth = 0;
    bool in_str = false;
    const char *s = p;
    for (const char *q = s; ; q++) {
        if (*q == 0) return false;         // 截断/畸形
        if (in_str) {
            if (*q == '\\') { q++; continue; }
            if (*q == '"') in_str = false;
            continue;
        }
        if (*q == '"') { in_str = true; }
        else if (*q == '{') depth++;
        else if (*q == '}') {
            if (--depth == 0) {
                size_t len = (size_t)(q - s + 1);
                if (len >= cap) len = cap - 1;
                memcpy(obj_buf, s, len);
                obj_buf[len] = 0;
                *cursor = q + 1;
                return true;
            }
        }
    }
}
