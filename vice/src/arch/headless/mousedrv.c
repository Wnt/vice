/** \file   mousedrv.c
 * \brief   Headless UI mouse driver stuff.
 *
 * \author  Marco van den Heuvel <blackystardust68@yahoo.com>
 */

/*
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

#include <stdio.h>

#include "vsyncapi.h"
#include "mouse.h"
#include "mousedrv.h"


void mousedrv_init(void)
{
    /* printf("%s\n", __func__); */
}

void mousedrv_mouse_changed(void)
{
    /* printf("%s\n", __func__); */
}

/* kernel-hive: the button functions of the emulated mice, for vicectl's PTR */
static const mouse_func_t *mouse_funcs = NULL;

int mousedrv_resources_init(const mouse_func_t *funcs)
{
    mouse_funcs = funcs;

    return 0;
}

void mouse_button(int bnumber, int state)
{
    if (mouse_funcs == NULL) {
        return;
    }
    if (bnumber == 0) {
        mouse_funcs->mbl(state);
    } else if (bnumber == 1) {
        mouse_funcs->mbr(state);
    }
}

int mousedrv_cmdline_options_init(void)
{
    /* printf("%s\n", __func__); */

    return 0;
}

