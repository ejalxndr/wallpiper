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

#include "color_scheme.h"

#include <dbus/dbus.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define PORTAL_TIMEOUT_MS 1000

/* unwraps nested variants down to a uint32 */
static bool read_uint32(DBusMessageIter *iter, uint32_t *out) {
  while (dbus_message_iter_get_arg_type(iter) == DBUS_TYPE_VARIANT) {
    DBusMessageIter inner;
    dbus_message_iter_recurse(iter, &inner);
    *iter = inner;
  }
  if (dbus_message_iter_get_arg_type(iter) != DBUS_TYPE_UINT32) {
    return false;
  }
  dbus_message_iter_get_basic(iter, out);
  return true;
}

static bool call_settings(DBusConnection *conn, const char *method,
                          uint32_t *out) {
  DBusMessage *msg = dbus_message_new_method_call(
      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.Settings", method);
  if (!msg) {
    return false;
  }
  const char *ns = "org.freedesktop.appearance";
  const char *key = "color-scheme";
  dbus_message_append_args(msg, DBUS_TYPE_STRING, &ns, DBUS_TYPE_STRING, &key,
                           DBUS_TYPE_INVALID);
  DBusError err;
  dbus_error_init(&err);
  DBusMessage *reply = dbus_connection_send_with_reply_and_block(
      conn, msg, PORTAL_TIMEOUT_MS, &err);
  dbus_message_unref(msg);
  if (!reply) {
    dbus_error_free(&err);
    return false;
  }
  DBusMessageIter iter;
  bool ok = dbus_message_iter_init(reply, &iter) && read_uint32(&iter, out);
  dbus_message_unref(reply);
  return ok;
}

wp_color_scheme_t wp_desktop_color_scheme(void) {
  DBusError err;
  dbus_error_init(&err);
  DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
  if (!conn) {
    dbus_error_free(&err);
    return WP_COLOR_SCHEME_UNKNOWN;
  }
  dbus_connection_set_exit_on_disconnect(conn, FALSE);

  uint32_t value = 0;
  /* ReadOne is the current method; Read is the deprecated one (version 1) */
  bool ok = call_settings(conn, "ReadOne", &value) ||
            call_settings(conn, "Read", &value);
  dbus_connection_close(conn);
  dbus_connection_unref(conn);
  if (!ok || value > WP_COLOR_SCHEME_LIGHT) {
    return WP_COLOR_SCHEME_UNKNOWN;
  }
  return (wp_color_scheme_t)value;
}
