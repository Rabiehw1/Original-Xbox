/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_HDD_IO_H
#define FW_XBOX_HDD_IO_H

#include <stdbool.h>
#include <stdint.h>

/* Hard disk files for titles (xbox-hdd-io.c). Pointer arguments use the
 * Xbox NT ABI structures: ANSI_STRING, OBJECT_ATTRIBUTES, IO_STATUS_BLOCK
 * and FILE_DIRECTORY_INFORMATION. */

bool xbox_hdd_is_handle(uint32_t handle);
/* Whether a name (with optional root handle) is on the hard disk. */
bool xbox_hdd_claims_name(uint32_t root, const void *name);

uint32_t xbox_hdd_create(uint32_t *handle, uint32_t access,
                         const void *object_attributes, void *iosb,
                         uint32_t share, uint32_t disposition, uint32_t options);
uint32_t xbox_hdd_close(uint32_t handle);
uint32_t xbox_hdd_read(uint32_t handle, void *iosb, void *out, uint32_t size,
                       const int64_t *offset);
uint32_t xbox_hdd_write(uint32_t handle, void *iosb, const void *in,
                        uint32_t size, const int64_t *offset);
uint32_t xbox_hdd_flush(uint32_t handle, void *iosb);
uint32_t xbox_hdd_query_information(uint32_t handle, void *iosb, void *out,
                                    uint32_t room, uint32_t kind);
uint32_t xbox_hdd_set_information(uint32_t handle, void *iosb, const void *in,
                                  uint32_t bytes, uint32_t kind);
uint32_t xbox_hdd_query_volume(uint32_t handle, void *iosb, void *out,
                               uint32_t room, uint32_t kind);
uint32_t xbox_hdd_query_directory(uint32_t handle, void *iosb, void *out,
                                  uint32_t room, uint32_t information_class,
                                  const void *pattern, uint8_t restart);

/* NtDeviceIoControlFile on a hard disk handle. Returns false if the
 * handle or code isn't handled here. */
bool xbox_hdd_device_control(uint32_t handle, uint32_t code, void *out,
                             uint32_t out_len, uint32_t *status,
                             uint32_t *information);

/* NtFsControlFile: lock, unlock and dismount a volume. */
bool xbox_hdd_fs_control(uint32_t handle, uint32_t code, uint32_t *status);

/* Drive letters linked to hard disk paths. Return false if the request
 * isn't for the hard disk. */
bool xbox_hdd_create_link(const void *name, const void *target,
                          uint32_t *status);
bool xbox_hdd_delete_link(const void *name, uint32_t *status);

enum { XBOX_HDD_LINK_TARGET_MAX = 156 };
/* Copy the target by value so opened handles survive link deletion. */
uint16_t xbox_hdd_link_target(const void *name, char *target);

/* Forget all handles and links (title start). */
void xbox_hdd_reset(void);

#endif
