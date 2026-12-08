# XIAO Console AMOLED — 最小全屏点亮工程
# 用参考工程 touch_2.16 的 esp_lcd_co5300 驱动，无 PSRAM、无 LVGL，
# CPU 填彩条 + DMA 发出，验证基础环境（硬件/SPI/面板初始化）。
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(s3_lit)
