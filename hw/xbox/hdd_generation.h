/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef XBOX_HDD_GENERATION_H
#define XBOX_HDD_GENERATION_H

#include "qemu/typedefs.h"

/* Create a blank FATX disk at path if one does not already exist. */
bool xbox_hdd_prepare(const char *path, Error **errp);

#endif
