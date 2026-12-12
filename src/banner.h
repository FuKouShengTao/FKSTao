/**
 * banner.h — 开机串口画面 + 网页彩蛋共用的 ASCII 艺术
 * 手机串口终端约 54 列，Serial.println / Log.raw 顶格打印不带时间戳前缀。
 * logo 每行都补齐到 BANNER_WIDTH（42）等宽，分隔线同宽，右边缘对齐不错位。
 *
 * unused 属性：本头被多个 .cpp 各自包含，某个 TU 没引用到的数组
 * 会被 gc-sections 删掉、不占 Flash，加属性只为消 warning。
 */
#pragma once

// 统一排版宽度：logo 每行与分隔线都对齐到这个列数（≤ 终端 54 列，不折行）
#define BANNER_WIDTH 42

// 品牌 logo：FKSTAO（5 行，每行补齐到 42 宽，等宽对齐）
// 开机串口 + "fkstao / logo" 彩蛋共用
static const char* BANNER_LOGO[] __attribute__((unused)) = {
  " ___   _  __ ____  _____    _     ___     ",
  "|  _| | |/ // ___||_   _|   / \\    / _ \\  ",
  "| |_  | ' / \\__  \\  | |    / _ \\  | | | | ",
  "|  _| | . \\  ___)   | |   / ___ \\ | |_| | ",
  "|_|   |_|\\_\\|____/  |_|  /_/   \\_\\  \\___/ ",
};
static const int BANNER_LOGO_LINES __attribute__((unused)) = 5;

// OK 字块（5 行 × 13 宽）—— "are you ok" 彩蛋用
static const char* EGG_BANNER[] __attribute__((unused)) = {
  "  ___   _  __",
  " / _ \\ | |/ /",
  "| | | || ' / ",
  "| |_| || . \\ ",
  " \\___/ |_|\\_\\",
};
static const int EGG_BANNER_LINES __attribute__((unused)) = 5;

// 爱心（4 行）—— "love / 爱心 / 喜欢你" 彩蛋用
static const char* EGG_HEART[] __attribute__((unused)) = {
  "   ***     ***   ",
  "  *****   *****  ",
  "   ***********   ",
  "     *******     ",
};
static const int EGG_HEART_LINES __attribute__((unused)) = 4;
