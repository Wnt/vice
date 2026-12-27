/*
 * drv-raw.c - RAW printer driver.
 *
 * Written by
 *  Andreas Boose <viceteam@t-online.de>
 *  groepaz <groepaz@gmx.net>
 *
 * This file is part of VICE, the Versatile Commodore Emulator.
 * See README for copyright notice.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

#include "vice.h"

#include <stdlib.h>

/* #define DEBUG_PRINTER */

#include "driver-select.h"
#include "drv-raw.h"
#include "log.h"
#include "output-select.h"
#include "output.h"
#include "printer.h"
#include "types.h"
#include "userport.h"

#ifdef DEBUG_PRINTER
#define DBG(x) log_printf  x
#else
#define DBG(x)
#endif

static int drv_raw_open(unsigned int prnr, unsigned int secondary)
{
    if (secondary == DRIVER_FIRST_OPEN) {
        DBG(("drv_raw_open(prnr:%u secondary:DRIVER_FIRST_OPEN) device:%u", prnr, 4 + prnr));
        output_parameter_t output_parameter;
        /* these are unused for non gfx output */
        output_parameter.maxcol = 480;
        output_parameter.maxrow = 66 * 9;
        output_parameter.dpi_x = 100;
        output_parameter.dpi_y = 100;

        return output_select_open(prnr, &output_parameter);
    }
    DBG(("drv_raw_open(prnr:%u secondary:%u) device:%u", prnr, secondary, 4 + prnr));
    return 0;
}

static void drv_raw_close(unsigned int prnr, unsigned int secondary)
{
    DBG(("drv_raw_close device:%u", 4 + prnr));
    if (secondary == DRIVER_LAST_CLOSE) {
        output_select_close(prnr);
    }
}

/* kernel-hive: VICE_PRINTER_RAW_CASE=1 keeps in the raw stream what a Commodore
   printer learns from the secondary address: OPEN 4,4,7 means the character set
   with lower case. It goes out as that printer's own code for the same thing, 17,
   which holds to the end of a line and is said again at the start of the next. */
static int raw_case_wanted(void)
{
    static int wanted = -1;

    if (wanted < 0) {
        const char *v = getenv("VICE_PRINTER_RAW_CASE");
        wanted = (v != NULL && v[0] == '1');
    }
    return wanted;
}

/* kernel-hive: VICE_PRINTER_RAW_SA=1 writes the secondary address before each byte.
   To an IEEE-488 printer (2022, 4022, 8023) it is what the byte means: text,
   a format, the lines of a page, the dots of a character, the line spacing. */
static int raw_sa_wanted(void)
{
    static int wanted = -1;

    if (wanted < 0) {
        const char *v = getenv("VICE_PRINTER_RAW_SA");
        wanted = (v != NULL && v[0] == '1');
    }
    return wanted;
}

static int raw_lower_case[NUM_OUTPUT_SELECT];
static int raw_line_begins[NUM_OUTPUT_SELECT];

static int drv_raw_putc(unsigned int prnr, unsigned int secondary, uint8_t b)
{
    DBG(("drv_raw_putc(prnr:%u) secondary %u data %02x.", prnr + 4, secondary, b));

    if (raw_sa_wanted()) {
        if (output_select_putc(prnr, (uint8_t)(secondary & 0x1f)) < 0) {
            return -1;
        }
    } else if (raw_case_wanted() && prnr < NUM_OUTPUT_SELECT) {
        int lower = (secondary == 7);

        if (lower != raw_lower_case[prnr] || (lower && raw_line_begins[prnr])) {
            raw_lower_case[prnr] = lower;
            if (output_select_putc(prnr, (uint8_t)(lower ? 17 : 145)) < 0) {
                return -1;
            }
        }
        raw_line_begins[prnr] = (b == 13);
    }
    if (output_select_putc(prnr, b) < 0) {
        return -1;
    }
    return 0;
}

static int drv_raw_getc(unsigned int prnr, unsigned int secondary, uint8_t *b)
{
    return output_select_getc(prnr, b);
}

static int drv_raw_flush(unsigned int prnr, unsigned int secondary)
{
    DBG(("drv_raw_flush(prnr:%u) device #%u secondary %u.", prnr, prnr + 4, secondary));

    return output_select_flush(prnr);
}

static int drv_raw_formfeed(unsigned int prnr)
{
    DBG(("drv_raw_formfeed(prnr:%u) device #%u.", prnr, prnr + 4));

    return output_select_formfeed(prnr);
}

static int drv_raw_select(unsigned int prnr)
{
    DBG(("drv_raw_select(prnr:%u) device:%u", prnr, 4 + prnr));
    if ((prnr == PRINTER_USERPORT) && (userport_get_device() == USERPORT_DEVICE_PRINTER)) {
        return drv_raw_open(prnr, DRIVER_FIRST_OPEN);
    }
    return 0;
}

int drv_raw_init_resources(void)
{
    driver_select_t driver_select = {
        .drv_name     = "raw",
        .ui_name      = "RAW",
        .drv_open     = drv_raw_open,
        .drv_close    = drv_raw_close,
        .drv_putc     = drv_raw_putc,
        .drv_getc     = drv_raw_getc,
        .drv_flush    = drv_raw_flush,
        .drv_formfeed = drv_raw_formfeed,
        .drv_select   = drv_raw_select,

        .printer      = true,
        .plotter      = true,
        .iec          = true,
        .ieee488      = true,
        .userport     = true,
        .text         = true,
        .graphics     = false
    };
    DBG(("drv_raw_init_resources"));
    driver_select_register(&driver_select);

    return 0;
}

void drv_raw_init(void)
{
    DBG(("drv_raw_init"));
}
