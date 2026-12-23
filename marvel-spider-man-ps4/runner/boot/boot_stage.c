// SPDX-License-Identifier: GPL-2.0-or-later
#include "boot_stage.h"
#include "runtime_patches.h"

/* bb_config.c: `key`'s value in config.ini; 0 if it has none. */
int bb_config_get(const char *path, const char *key, char *value, size_t size);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static void notify(BbSwitchBootProgress progress, void *context,
                   const char *step)
{
    if (progress)
        progress(step, context);
}

void bb_switch_boot_free(BbSwitchBootStage *stage)
{
    if (!stage)
        return;
    bb_boot_free(&stage->boot);
    free(stage->patches);
    memset(stage, 0, sizeof(*stage));
}

int bb_switch_boot_prepare(const char *game_dir, const char *patch_xml,
                           const char *settings, BbSwitchBootStage *out,
                           BbSwitchBootProgress progress, void *context,
                           char *error, size_t error_size)
{
    if (!out || !game_dir || !patch_xml || !error || !error_size) {
        if (error && error_size)
            snprintf(error, error_size, "missing boot-stage argument");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    error[0] = '\0';

    notify(progress, context, "content profile");
    if (bb_content_profile(game_dir, 1, &out->content, error, error_size))
        goto failed;

    notify(progress, context, "executable preparation");
    if (bb_boot_prepare(game_dir, &out->boot, error, error_size))
        goto failed;

    notify(progress, context, "PS4 system module linking");
    if (bb_boot_link(game_dir, &out->boot, error, error_size))
        goto failed;

    /* Stage 1 Spider-Man: skip Bloodborne.xml binary patches. */
    out->patches = NULL;
    out->patches_size = 0;

    notify(progress, context, "prepared image ready");
    return 0;

failed:
    bb_switch_boot_free(out);
    return -1;
}
