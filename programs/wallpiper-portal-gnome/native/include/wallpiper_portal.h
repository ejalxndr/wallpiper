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

#include <glib-object.h>

#define HAVE_EGL 1
#include <clutter/clutter.h>

G_BEGIN_DECLS
gboolean wallpiper_place_test_actor(GObject *backend, GObject *parent,
                                    GObject *below_sibling, int x, int y,
                                    int width, int height, GError **error);
gboolean wallpiper_portal_start(GObject *backend, GObject *parent,
                                GObject *display, GError **error);
void wallpiper_portal_stop(void);
GObject *wallpiper_portal_attach_mirror(GObject *container, int monitor_x,
                                        int monitor_y, int monitor_width,
                                        int monitor_height, gboolean expand);
void wallpiper_portal_mirror_set_rounded_clip_radius(GObject *mirror,
                                                     double radius);
void wallpiper_portal_mirror_set_rounded_clip_bounds(GObject *mirror, double x,
                                                     double y, double width,
                                                     double height);
G_END_DECLS
