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

#include "wallpaper_content.h"

struct _WallpiperWallpaperContent {
  GObject parent_instance;

  CoglPipeline *template_pipeline;
  CoglPipeline *pipeline;
  CoglTexture *texture;

  float monitor_width;
  float monitor_height;

  gboolean has_clip_bounds;
  float clip_x;
  float clip_y;
  float clip_width;
  float clip_height;
  float clip_radius;

  int loc_bounds;
  int loc_size;
  int loc_radius;
  int loc_aa;
};

static void clutter_content_iface_init(ClutterContentInterface *iface);

G_DEFINE_TYPE_WITH_CODE(WallpiperWallpaperContent, wallpiper_wallpaper_content,
                        G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(CLUTTER_TYPE_CONTENT,
                                              clutter_content_iface_init))

static const char *ROUNDED_CLIP_DECLS =
    "uniform vec4 wp_bounds;\n"
    "uniform vec2 wp_size;\n"
    "uniform float wp_radius;\n"
    "uniform float wp_aa;\n"
    "float wp_rounded_rect_alpha(vec2 uv) {\n"
    "  if (wp_radius <= 0.0) {\n"
    "    return 1.0;\n"
    "  }\n"
    "  vec2 p = uv * wp_size;\n"
    "  vec2 half_size = 0.5 * (wp_bounds.zw - wp_bounds.xy);\n"
    "  vec2 center = 0.5 * (wp_bounds.xy + wp_bounds.zw);\n"
    "  float r = min(wp_radius, min(half_size.x, half_size.y));\n"
    "  vec2 q = abs(p - center) - (half_size - vec2(r));\n"
    "  float dist = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;\n"
    "  return clamp(0.5 - dist / (2.0 * wp_aa), 0.0, 1.0);\n"
    "}\n";

static const char *ROUNDED_CLIP_POST =
    "cogl_color_out *= wp_rounded_rect_alpha(cogl_tex_coord0_in.xy);\n";

CoglPipeline *wallpiper_wallpaper_content_create_pipeline_template(
    CoglContext *cogl_context) {
  CoglPipeline *pipeline = cogl_pipeline_new(cogl_context);
  CoglSnippet *snippet = cogl_snippet_new(
      COGL_SNIPPET_HOOK_FRAGMENT, ROUNDED_CLIP_DECLS, ROUNDED_CLIP_POST);
  cogl_pipeline_add_snippet(pipeline, snippet);
  g_object_unref(snippet);
  return pipeline;
}

static void ensure_pipeline(WallpiperWallpaperContent *self) {
  if (self->pipeline || !self->template_pipeline)
    return;

  self->pipeline = cogl_pipeline_copy(self->template_pipeline);
  self->loc_bounds =
      cogl_pipeline_get_uniform_location(self->pipeline, "wp_bounds");
  self->loc_size =
      cogl_pipeline_get_uniform_location(self->pipeline, "wp_size");
  self->loc_radius =
      cogl_pipeline_get_uniform_location(self->pipeline, "wp_radius");
  self->loc_aa = cogl_pipeline_get_uniform_location(self->pipeline, "wp_aa");
}

static gboolean
wallpiper_wallpaper_content_get_preferred_size(ClutterContent *content,
                                               gfloat *width, gfloat *height) {
  (void)content;
  (void)width;
  (void)height;
  return FALSE;
}

static void wallpiper_wallpaper_content_paint_content(
    ClutterContent *content, ClutterActor *actor, ClutterPaintNode *root,
    ClutterPaintContext *paint_context) {
  (void)paint_context;
  WallpiperWallpaperContent *self = WALLPIPER_WALLPAPER_CONTENT(content);
  if (!self->texture || !self->pipeline)
    return;

  ClutterActorBox box;
  clutter_actor_get_content_box(actor, &box);
  float actor_w = box.x2 - box.x1;
  float actor_h = box.y2 - box.y1;
  if (actor_w <= 0.0f || actor_h <= 0.0f)
    return;

  guint8 opacity = clutter_actor_get_paint_opacity(actor);
  float alpha = (float)opacity / 255.0f;
  CoglColor color;
  cogl_color_init_from_4f(&color, alpha, alpha, alpha, alpha);
  cogl_pipeline_set_color(self->pipeline, &color);

  float mon_w = self->monitor_width > 0.0f ? self->monitor_width : actor_w;
  float mon_h = self->monitor_height > 0.0f ? self->monitor_height : actor_h;

  float bounds[4];
  if (self->has_clip_bounds) {
    bounds[0] = self->clip_x;
    bounds[1] = self->clip_y;
    bounds[2] = self->clip_x + self->clip_width;
    bounds[3] = self->clip_y + self->clip_height;
  } else {
    bounds[0] = 0.0f;
    bounds[1] = 0.0f;
    bounds[2] = mon_w;
    bounds[3] = mon_h;
  }

  float size[2] = {mon_w, mon_h};
  float radius = self->clip_radius > 0.0f ? self->clip_radius : 0.0f;
  float scale_x = mon_w / actor_w;
  float scale_y = mon_h / actor_h;
  float aa = 0.5f * (scale_x > scale_y ? scale_x : scale_y);
  if (aa < 0.5f)
    aa = 0.5f;

  if (self->loc_bounds >= 0)
    cogl_pipeline_set_uniform_float(self->pipeline, self->loc_bounds, 4, 1,
                                    bounds);
  if (self->loc_size >= 0)
    cogl_pipeline_set_uniform_float(self->pipeline, self->loc_size, 2, 1, size);
  if (self->loc_radius >= 0)
    cogl_pipeline_set_uniform_1f(self->pipeline, self->loc_radius, radius);
  if (self->loc_aa >= 0)
    cogl_pipeline_set_uniform_1f(self->pipeline, self->loc_aa, aa);

  ClutterPaintNode *node = clutter_pipeline_node_new(self->pipeline);
  clutter_paint_node_add_rectangle(node, &box);
  clutter_paint_node_add_child(root, node);
  clutter_paint_node_unref(node);
}

static void clutter_content_iface_init(ClutterContentInterface *iface) {
  iface->get_preferred_size = wallpiper_wallpaper_content_get_preferred_size;
  iface->paint_content = wallpiper_wallpaper_content_paint_content;
}

static void wallpiper_wallpaper_content_dispose(GObject *object) {
  WallpiperWallpaperContent *self = WALLPIPER_WALLPAPER_CONTENT(object);
  g_clear_object(&self->texture);
  g_clear_object(&self->pipeline);
  g_clear_object(&self->template_pipeline);
  G_OBJECT_CLASS(wallpiper_wallpaper_content_parent_class)->dispose(object);
}

static void
wallpiper_wallpaper_content_class_init(WallpiperWallpaperContentClass *klass) {
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->dispose = wallpiper_wallpaper_content_dispose;
}

static void wallpiper_wallpaper_content_init(WallpiperWallpaperContent *self) {
  self->loc_bounds = -1;
  self->loc_size = -1;
  self->loc_radius = -1;
  self->loc_aa = -1;
}

WallpiperWallpaperContent *
wallpiper_wallpaper_content_new(CoglPipeline *template_pipeline,
                                float monitor_width, float monitor_height) {
  WallpiperWallpaperContent *self =
      g_object_new(WALLPIPER_TYPE_WALLPAPER_CONTENT, NULL);
  if (template_pipeline)
    self->template_pipeline = g_object_ref(template_pipeline);
  self->monitor_width = monitor_width;
  self->monitor_height = monitor_height;
  return self;
}

void wallpiper_wallpaper_content_set_texture(WallpiperWallpaperContent *self,
                                             CoglTexture *texture) {
  g_return_if_fail(WALLPIPER_IS_WALLPAPER_CONTENT(self));

  g_set_object(&self->texture, texture);

  if (texture) {
    ensure_pipeline(self);
    if (self->pipeline) {
      cogl_pipeline_set_layer_texture(self->pipeline, 0, texture);
      cogl_pipeline_set_layer_filters(self->pipeline, 0,
                                      COGL_PIPELINE_FILTER_LINEAR,
                                      COGL_PIPELINE_FILTER_LINEAR);
      cogl_pipeline_set_layer_wrap_mode(self->pipeline, 0,
                                        COGL_PIPELINE_WRAP_MODE_CLAMP_TO_EDGE);
    }
  } else {
    g_clear_object(&self->pipeline);
    self->loc_bounds = -1;
    self->loc_size = -1;
    self->loc_radius = -1;
    self->loc_aa = -1;
  }

  clutter_content_invalidate(CLUTTER_CONTENT(self));
}

void wallpiper_wallpaper_content_set_rounded_clip_radius(
    WallpiperWallpaperContent *self, float radius) {
  g_return_if_fail(WALLPIPER_IS_WALLPAPER_CONTENT(self));

  if (radius < 0.0f)
    radius = 0.0f;
  if (self->clip_radius == radius)
    return;

  self->clip_radius = radius;
  clutter_content_invalidate(CLUTTER_CONTENT(self));
}

void wallpiper_wallpaper_content_set_rounded_clip_bounds(
    WallpiperWallpaperContent *self, float x, float y, float width,
    float height) {
  g_return_if_fail(WALLPIPER_IS_WALLPAPER_CONTENT(self));

  if (self->has_clip_bounds && self->clip_x == x && self->clip_y == y &&
      self->clip_width == width && self->clip_height == height) {
    return;
  }

  self->has_clip_bounds = TRUE;
  self->clip_x = x;
  self->clip_y = y;
  self->clip_width = width;
  self->clip_height = height;
  clutter_content_invalidate(CLUTTER_CONTENT(self));
}
