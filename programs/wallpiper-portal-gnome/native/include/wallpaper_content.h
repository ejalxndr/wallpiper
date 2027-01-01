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

#include <clutter/clutter.h>
#include <cogl/cogl.h>
#include <glib-object.h>

G_BEGIN_DECLS

#define WALLPIPER_TYPE_WALLPAPER_CONTENT                                       \
  (wallpiper_wallpaper_content_get_type())
G_DECLARE_FINAL_TYPE(WallpiperWallpaperContent, wallpiper_wallpaper_content,
                     WALLPIPER, WALLPAPER_CONTENT, GObject)

CoglPipeline *
wallpiper_wallpaper_content_create_pipeline_template(CoglContext *cogl_context);

WallpiperWallpaperContent *
wallpiper_wallpaper_content_new(CoglPipeline *template_pipeline,
                                float monitor_width, float monitor_height);

void wallpiper_wallpaper_content_set_texture(WallpiperWallpaperContent *self,
                                             CoglTexture *texture);

void wallpiper_wallpaper_content_set_rounded_clip_radius(
    WallpiperWallpaperContent *self, float radius);

void wallpiper_wallpaper_content_set_rounded_clip_bounds(
    WallpiperWallpaperContent *self, float x, float y, float width,
    float height);

G_END_DECLS
