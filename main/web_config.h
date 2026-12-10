/*
 * web_config.h — Web 配置模块 (SoftAP 配置热点 + 内置网页)
 *
 * 进入配置模式的途径:
 *   1. 开机时未配置 WiFi (自动)
 *   2. 待机时短按 MODE，再按一次退出
 *
 * 用法: 手机连接热点 "MeetingRec-XXXX"(无密码) → 弹出配置页
 *       (或浏览器打开 http://192.168.4.1) → 填写保存 → 设备自动重启生效
 */
#pragma once

/** 启动配置模式: 起 SoftAP + Web 服务, 阻塞直到退出或保存后重启。
 *  前提: WiFi 协议栈已 init(wifi_base_init 已调用或 wifi_sta_start 失败过) */
void config_portal_start(void);

void config_portal_stop(void);
