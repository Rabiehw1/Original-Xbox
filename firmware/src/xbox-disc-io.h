/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_DISC_IO_H
#define FW_XBOX_DISC_IO_H
#include <stdbool.h>
#include <stdint.h>

/* Insert (blocks != 0) or remove the disc. virtual_volume: mount its game
 * partition as a read-only hard-disk volume (see disc-volume.h). */
void xbox_disc_set_media(uint32_t blocks, bool virtual_volume);
uint8_t xbox_disc_last_failure(void);
void xbox_disc_note_dashboard(uint32_t reason, const char *target);
void xbox_disc_note_dvd_status(bool check, bool transport_error, bool missing_control);
void xbox_disc_note_packet(const uint8_t packet[12]);
bool xbox_disc_security_retried(void);
void xbox_disc_report_reads(void);
uint32_t xbox_disc_export(uint32_t ordinal);

bool xbox_disc_wait_ready(uint32_t handle, bool *ready);
bool xbox_disc_wait(uint32_t handle, uint32_t timeout, uint32_t *status);
bool xbox_disc_is_handle(uint32_t handle);

#endif
