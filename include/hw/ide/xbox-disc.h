/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What the Xbox DVD drive holds, for the rest of Coppermine (the host
 * options port in hw/xbox/xbox.c and the UI). There is one drive.
 */
#ifndef HW_IDE_XBOX_DISC_H
#define HW_IDE_XBOX_DISC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum XboxDiscKind {
    XBOX_DISC_EMPTY,
    /* Inserted, but no XDVDFS game partition at a known offset. */
    XBOX_DISC_NOT_XBOX,
    /* An Xbox game image without security data: the firmware mounts its
     * game partition as a read-only hard-disk volume. */
    XBOX_DISC_GAME,
    /* Full XGD1 with an optical drive present, but no SS companion. */
    XBOX_DISC_XGD1_NO_SS,
    /* An Xbox game image with security data from the user's own dump. */
    XBOX_DISC_GAME_WITH_SECURITY,
} XboxDiscKind;

XboxDiscKind xbox_disc_kind(void);
/* Local ISO/XISO before the machine exists. Zero if unknown. */
uint32_t xbox_disc_startup_title(const char *path);
/* Presentation only. Never changes the medium kind or drive responses. */
bool xbox_disc_virtual_volume(XboxDiscKind kind);

/*
 * True once for each image that was inserted and isn't an Xbox game
 * image, with its file name, so the UI can say so.
 */
bool xbox_disc_take_rejected(char *name, size_t room);

#endif
