// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// LVGL configuration for rendering the round UI on the host. Mirrors the
// flow3r build (config/sdkconfig.defaults.flow3r) where it matters for
// pixels: 16-bit colour, the same fonts, Tiny TTF.

#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_FORMAT_DEFAULT LV_COLOR_FORMAT_RGB565

#define LV_USE_STDLIB_MALLOC  LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING  LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB
#define LV_USE_OS             LV_OS_NONE

#define LV_USE_LOG       1
#define LV_LOG_LEVEL     LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF    1
#define LV_USE_ASSERT_NULL          1
#define LV_USE_ASSERT_MALLOC        1
#define LV_USE_ASSERT_STYLE         1
#define LV_USE_ASSERT_MEM_INTEGRITY 0
#define LV_USE_ASSERT_OBJ           1

#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_22 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_DEFAULT       &lv_font_montserrat_14

#define LV_USE_TINY_TTF             1
#define LV_TINY_TTF_FILE_SUPPORT    0
#define LV_TINY_TTF_CACHE_GLYPH_CNT 128

#define LV_USE_ARC   1
#define LV_USE_LABEL 1

// Not needed for rendering, and slow to build.
#define LV_BUILD_EXAMPLES 0
#define LV_BUILD_DEMOS    0
#define LV_USE_THEME_DEFAULT 1

#endif
