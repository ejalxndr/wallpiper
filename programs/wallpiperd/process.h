/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ethan Alexander
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#pragma once

#include <stddef.h>

typedef struct {
  int pids[256];
  size_t count;
} wp_pid_list_t;

void wp_kill_pids_gracefully(const int *pids, size_t count);

void wp_find_renderer_pids(wp_pid_list_t *out);
void wp_find_picker_pids(wp_pid_list_t *out);
void wp_find_webwallpaper_pids(wp_pid_list_t *out);

/* Tears down every process living in Wallpaper Engine's Wine prefix:
 * asks the prefix's wineserver to shut down (so the registry is saved), then
 * SIGKILLs anything still carrying the prefix's STEAM_COMPAT_DATA_PATH.
 *
 * Needed because the LD_PRELOAD guardian is a 64-bit library and cannot load
 * into 32-bit Wine processes such as wallpaper32.exe. A surviving
 * wallpaper32.exe keeps the old wineserver (and Wallpaper Engine's
 * single-instance state) alive, and the next launch hands off to it; it then
 * respawns the renderer with the previous daemon's (dead) guardian PID, which
 * immediately self-terminates, leaving a black wallpaper. */
void wp_terminate_wine_prefix(const char *reason);
