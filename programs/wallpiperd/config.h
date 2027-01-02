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

#include <stdbool.h>
#include <stddef.h>

bool wp_renderer_pid_path(char *out, size_t out_len);
bool wp_wrapper_pid_path(char *out, size_t out_len);
bool wp_tray_icon_path(char *out, size_t out_len);
/* Wallpaper Engine's application icon, written by the dwmapi shim, which the
 * tray derives a high resolution icon from */
bool wp_tray_hires_icon_path(char *out, size_t out_len);
bool wp_tray_click_path(char *out, size_t out_len);
bool wp_menu_file_path(char *out, size_t out_len);
bool wp_menu_command_path(char *out, size_t out_len);
/* written by the dwmapi shim: project.json of the wallpaper being shown */
bool wp_wallpaper_report_path(char *out, size_t out_len);
/* exists while the portal plays video wallpapers natively; the dwmapi shim
 * silences Wallpaper Engine's video audio then */
bool wp_native_video_flag_path(char *out, size_t out_len);
bool wp_tray_notray(void);
bool wp_tray_passthrough(void);
bool wp_cursor_pos_path(char *out, size_t out_len);
bool wp_window_state_path(char *out, size_t out_len);
bool wp_wine_fonts_dir(char *out, size_t out_len);
bool wp_font_cache_dir(char *out, size_t out_len);
bool wp_preload_path(char *out, size_t out_len);
bool wp_dwmapi_shim_path(char *out, size_t out_len);
bool wp_wine_builtin_dwmapi_path(char *out, size_t out_len);
bool wp_vk_layer_path(char *out, size_t out_len);
