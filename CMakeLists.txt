# LingJi-ESP32-LyraT
# 技术栈: ESP-IDF v5.5.6 + ESP-ADF v2.7 (ADF_PATH 指向 ~/esp/esp-adf-v2.7)
cmake_minimum_required(VERSION 3.5)

include($ENV{ADF_PATH}/CMakeLists.txt)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# ADF v2.7 老代码与 GCC14 新工具链的类型不匹配(如 dueros_service 的
# uint32_t/unsigned int)降级为警告, 不影响本固件运行路径
add_compile_options(-Wno-error=incompatible-pointer-types -Wno-error=int-conversion)

project(LingJi-ESP32-LyraT)
