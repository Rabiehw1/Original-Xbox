/*
 * coppermine User Interface
 *
 * Subsystem handling primary graphical user interface, which can be controlled
 * via mouse and keyboard or through any attached gamepad.
 *
 * Copyright (C) 2020-2021 Matt Borgerson
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef COPPERMINE_HUD_H
#define COPPERMINE_HUD_H

#include <SDL3/SDL.h>
#include <epoxy/gl.h>

#ifdef __cplusplus
extern "C" {
#endif

// Implemented in coppermine.c
int coppermine_is_fullscreen(void);
void coppermine_toggle_fullscreen(void);
SDL_Window *coppermine_get_window(void);
void coppermine_eject_disc(Error **errp);
void coppermine_load_disc(const char *path, Error **errp);
void coppermine_main_loop_lock(void);
void coppermine_main_loop_unlock(void);

// Implemented in coppermine_hud.cc
void coppermine_hud_init(SDL_Window *window, void *sdl_gl_context);
void coppermine_hud_cleanup(void);
void coppermine_hud_update(void);
void coppermine_hud_render(void);
void coppermine_hud_process_sdl_events(SDL_Event *event);
void coppermine_hud_should_capture_kbd_mouse(int *kbd, int *mouse);
void coppermine_hud_set_framebuffer_texture(GLuint tex, bool flip);

#ifdef __cplusplus
}
#endif

#endif
