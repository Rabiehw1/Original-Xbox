// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#ifdef _WIN32
void private_tv_ac97(const void *pcm, size_t bytes);
int private_tv_enabled(void);
int private_tv_setup(void);
int private_tv_window(void *window);
int private_tv_reject(const void *event);
int private_tv_capture(void *stream);
void power_on_args(int *count, char **args);
int power_on_active(void);
int power_on_tick(int volume, int picture_ready);
const unsigned char *power_on_pixels(void);
unsigned power_on_serial(void);
void power_on_cancel(void);
#else
#define private_tv_enabled() 0
#define private_tv_setup() 1
#define private_tv_window(w) 1
#define private_tv_reject(e) 0
#define private_tv_capture(s) 1
#define power_on_args(count, args) ((void)0)
#define power_on_active() 0
#define power_on_tick(volume, picture_ready) 0
#define power_on_pixels() 0
#define power_on_serial() 0u
#define power_on_cancel() ((void)0)
#endif
#ifdef __cplusplus
}
#endif
