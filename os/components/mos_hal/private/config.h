/* Private shim: the vendor EPDiy LCD driver includes "config.h" for its
 * (optional) probe switches. Mos keeps board facts in mos_board.h; this file
 * only satisfies that include from within mos_hal's private include path.
 * It must not be exported to other components.
 */
#pragma once

#include "mos_board.h"

/* EPDiy LCD probe hooks: keep the vendor defaults (no pad probing). */
#define EPD_LCD_PROBE_BOUNCE 8
#define EPD_LCD_PROBE_ALWAYS_ON 1
#define EPD_LCD_PROBE_PCLK_ON_PAD 0
#define EPD_LCD_PROBE_D0_TOGGLE 0
