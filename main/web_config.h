/*
 * web_config.h — Web 配置模块 (SoftAP 配置热点 + 内置网页)
 *
 * 进入配置模式的途径:
 *   1. 开机时未配置 WiFi / WiFi 连接失败 (自动)
 *   2. 待机时长按 REC 键 3 秒 (手动, 出差换场地用)
 *
 * 用法: 手机连接热点 "MeetingRec-XXXX"(无密码) → 弹出配置页
 *       (或浏览器打开 http://192.168.4.1) → 填写保存 → 设备自动重启生效
 */
#pragma once

/** 启动配置模式: 起 SoftAP + Web 服务, 阻塞直到设备重启(保存后)。
 *  前提: WiFi 协议栈已 init(wifi_base_init 已调用或 wifi_sta_start 失败过) */
void config_portal_start(void);
