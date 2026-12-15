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

/*
 * Native video playback hand-off.
 *
 * Under Wine, Wallpaper Engine decodes video in software and moves every
 * frame through Media Foundation with CPU copies, which caps 4K video far
 * below its frame rate. While Wallpaper Engine has a video wallpaper open,
 * this asks the portal to play the same file itself (GPU-decoded) and pauses
 * Wallpaper Engine; when it switches away, the portal stops and Wallpaper
 * Engine resumes.
 *
 * Disabled with WALLPIPER_NATIVE_VIDEO=0, or automatically when the portal
 * doesn't support it.
 */
void wp_native_video_start(const char *portal_name);

/* Turns the portal's native playback off (daemon shutdown). */
void wp_native_video_stop(void);
