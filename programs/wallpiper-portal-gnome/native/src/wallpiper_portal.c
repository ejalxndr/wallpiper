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

#include "wallpiper_portal.h"
#include "actor_stacking.h"
#include "capture_listener.h"
#include "ctl_listener.h"
#include "egl_import.h"
#include "error.h"
#include "monitor_geometry.h"
#include "mutter_private.h"
#include "portal_state.h"
#include "protocol.h"
#include "wallpaper_content.h"

static WallpiperPortalState *portal_state = NULL;

static CoglTexture *find_active_texture_for_monitor(WallpiperPortalState *state,
                                                    gint32 monitor_x,
                                                    gint32 monitor_y) {
  for (int i = 0; i < WP_MAX_CAPTURE_CHANNELS; i++) {
    WallpiperCaptureChannel *ch = &state->channels[i];
    if (!ch->active || ch->monitor.x != monitor_x ||
        ch->monitor.y != monitor_y) {
      continue;
    }
    if (ch->current_slot_idx < 0 ||
        ch->current_slot_idx >= WP_CAPTURE_SLOT_COUNT) {
      continue;
    }
    WallpiperCaptureSlot *slot = &ch->slots[ch->current_slot_idx];
    if (slot->used && slot->texture) {
      return slot->texture;
    }
  }
  return NULL;
}

static void on_mirror_actor_destroy(ClutterActor *actor, gpointer user_data) {
  (void)actor;
  WallpiperMirrorEntry *entry = user_data;
  if (entry->state) {
    entry->state->mirrors = g_list_remove(entry->state->mirrors, entry);
  }
  entry->actor = NULL;
  entry->destroy_handler_id = 0;
  g_clear_object(&entry->content);
  g_free(entry);
}

void wallpiper_portal_mirrors_update_monitor(WallpiperPortalState *state,
                                             gint32 monitor_x, gint32 monitor_y,
                                             CoglTexture *texture) {
  if (!state)
    return;

  for (GList *l = state->mirrors; l; l = l->next) {
    WallpiperMirrorEntry *entry = l->data;
    if (entry->monitor_x != monitor_x || entry->monitor_y != monitor_y)
      continue;
    wallpiper_wallpaper_content_set_texture(entry->content, texture);
    if (texture) {
      clutter_actor_show(entry->actor);
    } else {
      clutter_actor_hide(entry->actor);
    }
  }
}

static void destroy_all_mirrors(WallpiperPortalState *state) {
  while (state->mirrors) {
    WallpiperMirrorEntry *entry = state->mirrors->data;
    state->mirrors = g_list_delete_link(state->mirrors, state->mirrors);
    if (entry->actor && entry->destroy_handler_id) {
      g_signal_handler_disconnect(entry->actor, entry->destroy_handler_id);
      entry->destroy_handler_id = 0;
    }
    if (entry->actor) {
      clutter_actor_destroy(entry->actor);
      entry->actor = NULL;
    }
    g_clear_object(&entry->content);
    g_free(entry);
  }
}

/**
 * wallpiper_portal_attach_mirror:
 * @container: (transfer none): a ClutterActor container to add the mirror to
 * @monitor_x: logical X coordinate of the monitor
 * @monitor_y: logical Y coordinate of the monitor
 * @monitor_width: logical width of the monitor
 * @monitor_height: logical height of the monitor
 * @expand: whether the actor should expand inside its parent layout manager
 *
 * Returns: (transfer none) (nullable): the created mirror actor as a #GObject
 */
GObject *wallpiper_portal_attach_mirror(GObject *container, int monitor_x,
                                        int monitor_y, int monitor_width,
                                        int monitor_height, gboolean expand) {
  if (!portal_state || !container || !CLUTTER_IS_ACTOR(container))
    return NULL;

  ClutterActor *actor = clutter_actor_new();
  clutter_actor_set_reactive(actor, FALSE);
  if (expand) {
    clutter_actor_set_x_expand(actor, TRUE);
    clutter_actor_set_y_expand(actor, TRUE);
  } else {
    clutter_actor_set_position(actor, 0.0f, 0.0f);
    clutter_actor_set_size(actor, (float)monitor_width, (float)monitor_height);
  }

  WallpiperWallpaperContent *content = wallpiper_wallpaper_content_new(
      portal_state->mirror_pipeline_template, (float)monitor_width,
      (float)monitor_height);
  clutter_actor_set_content(actor, CLUTTER_CONTENT(content));

  CoglTexture *texture =
      find_active_texture_for_monitor(portal_state, monitor_x, monitor_y);
  if (texture) {
    wallpiper_wallpaper_content_set_texture(content, texture);
    clutter_actor_show(actor);
  } else {
    clutter_actor_hide(actor);
  }

  clutter_actor_add_child(CLUTTER_ACTOR(container), actor);

  WallpiperMirrorEntry *entry = g_new0(WallpiperMirrorEntry, 1);
  entry->actor = actor;
  entry->content = content;
  entry->monitor_x = monitor_x;
  entry->monitor_y = monitor_y;
  entry->state = portal_state;
  entry->destroy_handler_id = g_signal_connect(
      actor, "destroy", G_CALLBACK(on_mirror_actor_destroy), entry);
  portal_state->mirrors = g_list_prepend(portal_state->mirrors, entry);

  return G_OBJECT(actor);
}

/**
 * wallpiper_portal_mirror_set_rounded_clip_radius:
 * @mirror: (transfer none): a mirror actor returned by
 *   wallpiper_portal_attach_mirror()
 * @radius: rounded corner clip radius in monitor-local logical pixels
 */
void wallpiper_portal_mirror_set_rounded_clip_radius(GObject *mirror,
                                                     double radius) {
  if (!mirror || !CLUTTER_IS_ACTOR(mirror))
    return;

  ClutterContent *content = clutter_actor_get_content(CLUTTER_ACTOR(mirror));
  if (content && WALLPIPER_IS_WALLPAPER_CONTENT(content)) {
    wallpiper_wallpaper_content_set_rounded_clip_radius(
        WALLPIPER_WALLPAPER_CONTENT(content), (float)radius);
  }
}

/**
 * wallpiper_portal_mirror_set_rounded_clip_bounds:
 * @mirror: (transfer none): a mirror actor returned by
 *   wallpiper_portal_attach_mirror()
 * @x: left edge of clip rect in monitor-local logical coordinates
 * @y: top edge of clip rect in monitor-local logical coordinates
 * @width: width of clip rect in monitor-local logical coordinates
 * @height: height of clip rect in monitor-local logical coordinates
 */
void wallpiper_portal_mirror_set_rounded_clip_bounds(GObject *mirror, double x,
                                                     double y, double width,
                                                     double height) {
  if (!mirror || !CLUTTER_IS_ACTOR(mirror))
    return;

  ClutterContent *content = clutter_actor_get_content(CLUTTER_ACTOR(mirror));
  if (content && WALLPIPER_IS_WALLPAPER_CONTENT(content)) {
    wallpiper_wallpaper_content_set_rounded_clip_bounds(
        WALLPIPER_WALLPAPER_CONTENT(content), (float)x, (float)y, (float)width,
        (float)height);
  }
}

static void on_monitors_changed(MetaMonitorManager *manager,
                                gpointer user_data) {
  (void)manager;
  WallpiperPortalState *state = (WallpiperPortalState *)user_data;
  // WallpiperMonitorGeometry geometry =
  //     wallpiper_monitor_detect_primary(state->backend);
  // state->geometry = geometry;

  // g_message("wallpiper-gnome: monitor geometry changed %ux%u at (%d,%d), "
  //           "logical %ux%u, scale %g",
  //           geometry.width, geometry.height, geometry.x, geometry.y,
  //           geometry.logical_width, geometry.logical_height, geometry.scale);

  WallpiperMonitorGeometry monitors[WP_MAX_CAPTURE_CHANNELS];
  guint count = 0;
  wallpiper_monitor_detect_all(state->backend, monitors,
                               WP_MAX_CAPTURE_CHANNELS, &count);

  for (int i = 0; i < WP_MAX_CAPTURE_CHANNELS; i++) {
    WallpiperCaptureChannel *ch = &state->channels[i];
    if (!ch->active)
      continue;
    for (guint j = 0; j < count; j++) {
      if (monitors[j].x == ch->monitor.x && monitors[j].y == ch->monitor.y) {
        ch->monitor = monitors[j];
        clutter_actor_set_position(ch->display_actor, monitors[j].x,
                                   monitors[j].y);
        clutter_actor_set_size(ch->display_actor, monitors[j].logical_width,
                               monitors[j].logical_height);
        break;
      }
    }
  }
}

gboolean wallpiper_portal_start(GObject *backend_obj, GObject *parent_obj,
                                GObject *display_obj, GError **error) {
  if (portal_state) {
    g_set_error(error, WALLPIPER_ERROR, 0, "portal already running");
    return FALSE;
  }

  if (!META_IS_BACKEND(backend_obj)) {
    g_set_error(error, WALLPIPER_ERROR, 0,
                "backend argument is not a MetaBackend");
    return FALSE;
  }

  if (!CLUTTER_IS_ACTOR(parent_obj)) {
    g_set_error(error, WALLPIPER_ERROR, 0,
                "parent argument is not a ClutterActor");
    return FALSE;
  }

  if (!META_IS_DISPLAY(display_obj)) {
    g_set_error(error, WALLPIPER_ERROR, 0,
                "display argument is not a MetaDisplay");
    return FALSE;
  }

  MetaBackend *backend = META_BACKEND(backend_obj);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend(backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context(clutter_backend);
  EGLDisplay egl_display = wallpiper_egl_get_display(cogl_context);

  if (!egl_display) {
    g_set_error(error, WALLPIPER_ERROR, 0,
                "could not get Mutter's EGLDisplay from Cogl");
    return FALSE;
  }

  // WallpiperMonitorGeometry geometry =
  // wallpiper_monitor_detect_primary(backend); g_message("wallpiper-gnome:
  // detected monitor geometry %ux%u at (%d,%d), "
  //           "logical %ux%u",
  //           geometry.width, geometry.height, geometry.x, geometry.y,
  //           geometry.logical_width, geometry.logical_height);

  WallpiperPortalState *state = g_new0(WallpiperPortalState, 1);
  state->backend = backend;
  state->cogl_context = cogl_context;
  state->egl_display = egl_display;
  state->mirror_pipeline_template =
      wallpiper_wallpaper_content_create_pipeline_template(cogl_context);
  // state->geometry = geometry;
  for (int ch = 0; ch < WP_MAX_CAPTURE_CHANNELS; ch++) {
    state->channels[ch].current_slot_idx = -1;
  }

  ClutterActor *parent = CLUTTER_ACTOR(parent_obj);
  state->parent = parent;

  MetaMonitorManager *monitor_manager =
      meta_backend_get_monitor_manager(backend);
  if (monitor_manager) {
    state->monitors_changed_handler_id =
        g_signal_connect(monitor_manager, "monitors-changed",
                         G_CALLBACK(on_monitors_changed), state);
  }

  state->meta_display = META_DISPLAY(display_obj);
  wallpiper_actor_stacking_connect(state);

  if (!wallpiper_capture_listener_start(state, error)) {
    wallpiper_actor_stacking_disconnect(state);
    if (monitor_manager && state->monitors_changed_handler_id) {
      g_signal_handler_disconnect(monitor_manager,
                                  state->monitors_changed_handler_id);
    }
    g_clear_object(&state->mirror_pipeline_template);
    g_free(state);
    return FALSE;
  }

  if (!wallpiper_ctl_listener_start(state, error)) {
    wallpiper_capture_listener_stop(state);
    wallpiper_actor_stacking_disconnect(state);
    if (monitor_manager && state->monitors_changed_handler_id) {
      g_signal_handler_disconnect(monitor_manager,
                                  state->monitors_changed_handler_id);
    }
    g_clear_object(&state->mirror_pipeline_template);
    g_free(state);
    return FALSE;
  }

  portal_state = state;

  g_message("wallpiper-gnome: portal started: capture socket %s, ctl socket %s",
            WALLPIPER_CAPTURE_SOCKET_PATH, WALLPIPER_CTL_SOCKET_PATH);

  return TRUE;
}

void wallpiper_portal_stop(void) {
  if (!portal_state)
    return;

  MetaMonitorManager *monitor_manager =
      meta_backend_get_monitor_manager(portal_state->backend);
  if (monitor_manager && portal_state->monitors_changed_handler_id) {
    g_signal_handler_disconnect(monitor_manager,
                                portal_state->monitors_changed_handler_id);
  }

  destroy_all_mirrors(portal_state);
  wallpiper_ctl_listener_stop(portal_state);
  wallpiper_capture_listener_stop(portal_state);
  wallpiper_actor_stacking_disconnect(portal_state);
  g_clear_object(&portal_state->mirror_pipeline_template);

  g_free(portal_state);
  portal_state = NULL;

  g_message("wallpiper-gnome: portal stopped");
}
