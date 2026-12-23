// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the console's own fonts (pl:u shared fonts, plain TrueType in shared
// memory), for the trophy popup. pl stays open: the fonts live in its shared memory.
#include <switch.h>

#include <stddef.h>

const void *bb_switch_shared_font(int type, size_t *size)
{
    static int opened; // 1 open, -1 failed
    if (!opened)
        opened = R_SUCCEEDED(plInitialize(PlServiceType_User)) ? 1 : -1;
    if (opened < 0 || type < 0 || type >= PlSharedFontType_Total)
        return NULL;
    PlFontData font = {0};
    if (R_FAILED(plGetSharedFontByType(&font, (PlSharedFontType)type)) || !font.address || font.size < 12)
        return NULL;
    *size = font.size;
    return font.address;
}
