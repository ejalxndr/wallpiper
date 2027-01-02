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

#include "log.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CURSOR_POLL_INTERVAL_US 8000
#define WINDOW_STATE_POLL_DIVIDER 25 /* ~200 ms */

#define TARGET_PROCESS_WAIT_ATTEMPTS 50
#define TARGET_PROCESS_WAIT_INTERVAL_US 100000

#define WP_CURSOR_IPC_MAGIC 0x57504332u
#define WP_WINDOW_STATE_IPC_MAGIC 0x57505753u
#define WP_WINDOW_STATE_MAX_MONITORS 16

typedef struct {
  int32_t x;
  int32_t y;
  int32_t phys_w;
  int32_t phys_h;
  uint32_t is_primary;
  uint32_t flags;
} wp_window_state_monitor_ipc_t;

typedef struct {
  uint32_t magic;
  uint32_t count;
  wp_window_state_monitor_ipc_t monitors[WP_WINDOW_STATE_MAX_MONITORS];
} wp_window_state_ipc_t;

typedef struct {
  uint32_t magic;
  int32_t x;
  int32_t y;
  uint32_t has_monitor;
  int32_t u_fp;
  int32_t v_fp;
  int32_t scx_fp;
  int32_t scy_fp;
  int32_t phys_w;
  int32_t phys_h;
  uint32_t buttons;
  uint32_t press_seq;
  uint32_t release_seq;
} wp_cursor_ipc_t;

/*
 * Only wallpaper64.exe reads the cursor file (loader/coff/cursor.c), which
 * also forwards the cursor into web wallpapers, so webwallpaper64.exe and its
 * Chromium subprocesses must not each poll the portal for it.
 */
static const char *const target_process_names[] = {"wallpaper64.exe"};

static bool ctl_socket_path(char *out, size_t out_len) {
  const char *path = getenv("WALLPIPER_PORTAL_CTL_SOCKET");
  if (!path || path[0] == '\0') {
    return false;
  }
  int n = snprintf(out, out_len, "%s", path);
  return n > 0 && (size_t)n < out_len;
}

static bool ctl_query(const char *cmd, char *buf, size_t buf_len) {
  char path[256];
  if (!ctl_socket_path(path, sizeof(path))) {
    return false;
  }
  size_t path_len = strlen(path);
  if (path_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
    return false;
  }

  int sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0) {
    return false;
  }

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path, path_len);

  if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    close(sock);
    return false;
  }

  size_t cmd_len = strlen(cmd);
  if (write(sock, cmd, cmd_len) != (ssize_t)cmd_len) {
    close(sock);
    return false;
  }

  size_t total = 0;
  while (total < buf_len - 1) {
    ssize_t n = read(sock, buf + total, buf_len - 1 - total);
    if (n <= 0) {
      break;
    }
    total += (size_t)n;
  }
  close(sock);
  buf[total] = '\0';
  return total > 0;
}

static bool query_cursor_pos(wp_cursor_ipc_t *out) {
  char buf[128];
  if (!ctl_query("CURSOR_POS\n", buf, sizeof(buf))) {
    return false;
  }

  memset(out, 0, sizeof(*out));
  int matched = sscanf(buf, "CURSOR_POS %d %d %d %d %d %d %d %d", &out->x,
                       &out->y, &out->u_fp, &out->v_fp, &out->scx_fp,
                       &out->scy_fp, &out->phys_w, &out->phys_h);
  if (matched >= 8) {
    out->magic = WP_CURSOR_IPC_MAGIC;
    out->has_monitor = 1;
    return true;
  }
  if (matched >= 2) {
    out->magic = WP_CURSOR_IPC_MAGIC;
    out->has_monitor = 0;
    return true;
  }
  return false;
}

static bool query_cursor_buttons(uint32_t *buttons, uint32_t *press_seq,
                                 uint32_t *release_seq, bool *supported) {
  char buf[64];
  if (!ctl_query("CURSOR_BUTTONS\n", buf, sizeof(buf))) {
    return false;
  }
  if (strncmp(buf, "ERR unrecognized", 16) == 0) {
    *supported = false;
    return false;
  }
  unsigned b = 0, p = 0, r = 0;
  if (sscanf(buf, "CURSOR_BUTTONS %u %u %u", &b, &p, &r) == 3) {
    *buttons = (uint32_t)b;
    *press_seq = (uint32_t)p;
    *release_seq = (uint32_t)r;
    return true;
  }
  return false;
}

static bool query_window_state(wp_window_state_ipc_t *out, bool *supported) {
  char buf[1024];
  if (!ctl_query("WINDOW_STATE\n", buf, sizeof(buf))) {
    return false;
  }
  if (strncmp(buf, "ERR unrecognized", 16) == 0) {
    *supported = false;
    return false;
  }
  if (strncmp(buf, "WINDOW_STATE ", 13) != 0) {
    return false;
  }

  memset(out, 0, sizeof(*out));
  const char *p = buf + 13;
  char *end = NULL;
  unsigned long declared = strtoul(p, &end, 10);
  if (end == p) {
    return false;
  }
  p = end;

  uint32_t count = 0;
  while (*p && count < declared && count < WP_WINDOW_STATE_MAX_MONITORS) {
    while (*p == ' ' || *p == '\t') {
      p++;
    }
    if (*p == '\0' || *p == '\n' || *p == '\r') {
      break;
    }

    int x = 0, y = 0, pw = 0, ph = 0;
    unsigned primary = 0, flags = 0;
    int consumed = 0;
    if (sscanf(p, "%d,%d,%d,%d,%u,%u%n", &x, &y, &pw, &ph, &primary, &flags,
               &consumed) != 6 ||
        consumed <= 0) {
      break;
    }
    out->monitors[count].x = x;
    out->monitors[count].y = y;
    out->monitors[count].phys_w = pw;
    out->monitors[count].phys_h = ph;
    out->monitors[count].is_primary = primary ? 1u : 0u;
    out->monitors[count].flags = flags;
    count++;
    p += consumed;
  }

  out->magic = WP_WINDOW_STATE_IPC_MAGIC;
  out->count = count;
  return true;
}

static int open_env_output_file(const char *env_name) {
  const char *path = getenv(env_name);
  if (!path || path[0] == '\0') {
    return -1;
  }
  return open(path, O_WRONLY | O_CREAT, 0644);
}

static bool read_comm(char *out, size_t out_len) {
  FILE *f = fopen("/proc/self/comm", "r");
  if (!f) {
    return false;
  }
  size_t n = fread(out, 1, out_len - 1, f);
  fclose(f);
  while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) {
    n--;
  }
  out[n] = '\0';
  return true;
}

bool interpose_is_target_process(void) {
  static int cached = -1;
  int c = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (c == 1) {
    return true;
  }

  bool result = false;

  char comm[256];
  if (read_comm(comm, sizeof(comm))) {
    for (size_t i = 0;
         i < sizeof(target_process_names) / sizeof(target_process_names[0]);
         i++) {
      if (strcmp(comm, target_process_names[i]) == 0) {
        result = true;
        break;
      }
    }
  }

  if (result) {
    __atomic_store_n(&cached, 1, __ATOMIC_RELAXED);
  }
  return result;
}

static void *cursor_forward_thread(void *arg) {
  (void)arg;

  int attempt = 0;
  while (!interpose_is_target_process()) {
    attempt++;
    if (attempt >= TARGET_PROCESS_WAIT_ATTEMPTS) {
      return NULL;
    }
    usleep(TARGET_PROCESS_WAIT_INTERVAL_US);
  }

  int fd = open_env_output_file("WALLPIPER_CURSOR_POS_FILE");
  int ws_fd = open_env_output_file("WALLPIPER_WINDOW_STATE_FILE");
  if (fd < 0 && ws_fd < 0) {
    wp_log("cursor forward: neither WALLPIPER_CURSOR_POS_FILE nor "
           "WALLPIPER_WINDOW_STATE_FILE is set or openable, disabled");
    return NULL;
  }

  bool buttons_supported = true;
  uint32_t buttons = 0, press_seq = 0, release_seq = 0;

  bool window_state_supported = (ws_fd >= 0);
  bool have_last_ws = false;
  wp_window_state_ipc_t last_ws;
  memset(&last_ws, 0, sizeof(last_ws));
  unsigned int tick = 0;

  for (;;) {
    if (fd >= 0) {
      wp_cursor_ipc_t payload;
      if (query_cursor_pos(&payload)) {
        if (buttons_supported) {
          query_cursor_buttons(&buttons, &press_seq, &release_seq,
                               &buttons_supported);
        }
        payload.buttons = buttons;
        payload.press_seq = press_seq;
        payload.release_seq = release_seq;
        if (pwrite(fd, &payload, sizeof(payload), 0) !=
            (ssize_t)sizeof(payload)) {
          wp_log("cursor forward: pwrite failed");
        }
      }
    }

    if (window_state_supported && (tick % WINDOW_STATE_POLL_DIVIDER) == 0) {
      wp_window_state_ipc_t ws;
      if (query_window_state(&ws, &window_state_supported)) {
        if (!have_last_ws || memcmp(&ws, &last_ws, sizeof(ws)) != 0) {
          if (pwrite(ws_fd, &ws, sizeof(ws), 0) != (ssize_t)sizeof(ws)) {
            wp_log("window state forward: pwrite failed");
          } else {
            last_ws = ws;
            have_last_ws = true;
          }
        }
      }
    }

    tick++;
    usleep(CURSOR_POLL_INTERVAL_US);
  }

  return NULL;
}

__attribute__((constructor)) static void wp_start_cursor_forward(void) {
  pthread_t thread;
  if (pthread_create(&thread, NULL, cursor_forward_thread, NULL) != 0) {
    wp_log("cursor forward: pthread_create failed");
    return;
  }
  pthread_detach(thread);
}
