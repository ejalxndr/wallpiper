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

#include "process.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "signals.h"

#include "wallpiper/steam_paths.h"

static bool pid_alive(int pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d", pid);
  return access(path, F_OK) == 0;
}

void wp_kill_pids_gracefully(const int *pids, size_t count) {
  for (size_t i = 0; i < count; i++) {
    int res = kill(pids[i], SIGTERM);
    printf("SIGTERM pid=%d -> %s\n", pids[i], res == 0 ? "ok" : "failed");
  }

  for (int attempt = 0; attempt < 30; attempt++) {
    bool any_alive = false;
    for (size_t i = 0; i < count; i++) {
      if (pid_alive(pids[i])) {
        any_alive = true;
        break;
      }
    }
    if (!any_alive) {
      return;
    }
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
    nanosleep(&ts, NULL);
  }

  for (size_t i = 0; i < count; i++) {
    if (pid_alive(pids[i])) {
      int res = kill(pids[i], SIGKILL);
      printf("pid=%d still alive after SIGTERM grace period, SIGKILL -> %s\n",
             pids[i], res == 0 ? "ok" : "failed");
    }
  }
}

static bool read_comm(int pid, char *out, size_t out_len) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/comm", pid);
  FILE *f = fopen(path, "r");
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

static bool read_cmdline(int pid, char *out, size_t out_len) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
  FILE *f = fopen(path, "r");
  if (!f) {
    return false;
  }
  size_t n = fread(out, 1, out_len - 1, f);
  fclose(f);
  out[n] = '\0';
  return true;
}

static void scan_proc_pids(wp_pid_list_t *out,
                           bool (*matches)(int pid, const void *ctx),
                           const void *ctx) {
  out->count = 0;

  DIR *dir = opendir("/proc");
  if (!dir) {
    return;
  }

  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    char *end = NULL;
    long pid = strtol(entry->d_name, &end, 10);
    if (end == entry->d_name || *end != '\0' || pid <= 0) {
      continue;
    }
    if (matches((int)pid, ctx)) {
      if (out->count < sizeof(out->pids) / sizeof(out->pids[0])) {
        out->pids[out->count++] = (int)pid;
      }
    }
  }
  closedir(dir);
}

static bool comm_is_renderer(int pid, const void *ctx) {
  (void)ctx;
  char comm[256];
  if (!read_comm(pid, comm, sizeof(comm)) ||
      strcmp(comm, "wallpaper64.exe") != 0) {
    return false;
  }
  /* `wallpaper64.exe -control ...` (sent by wallpiperctl) is a short-lived
   * client forwarding a command to the real renderer. Arguments in
   * /proc/<pid>/cmdline are NUL-separated, so search the bytes read. */
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
  FILE *f = fopen(path, "r");
  if (f) {
    char cmdline[8192];
    size_t n = fread(cmdline, 1, sizeof(cmdline), f);
    fclose(f);
    if (memmem(cmdline, n, "-control", 8) != NULL) {
      return false;
    }
  }
  return true;
}

void wp_find_renderer_pids(wp_pid_list_t *out) {
  scan_proc_pids(out, comm_is_renderer, NULL);
}

static bool cmdline_contains(int pid, const void *ctx) {
  const char *needle = ctx;
  char cmdline[8192];
  if (!read_cmdline(pid, cmdline, sizeof(cmdline))) {
    return false;
  }
  return memmem(cmdline, strlen(cmdline) + 1, needle, strlen(needle)) != NULL;
}

void wp_find_picker_pids(wp_pid_list_t *out) {
  scan_proc_pids(out, cmdline_contains, "wallpaperui.exe");
}

void wp_find_webwallpaper_pids(wp_pid_list_t *out) {
  scan_proc_pids(out, cmdline_contains, "webwallpaper64.exe");
}

static void sleep_ms(long ms) {
  struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

/* true if /proc/<pid>/environ contains `entry` as a complete NAME=value
 * record (entry must not include the trailing NUL) */
static bool environ_has_entry(int pid, const char *entry) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/environ", pid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }

  size_t cap = 64 * 1024;
  size_t len = 0;
  char *buf = malloc(cap);
  if (!buf) {
    close(fd);
    return false;
  }
  for (;;) {
    if (len == cap) {
      if (cap >= 4 * 1024 * 1024) {
        break;
      }
      char *grown = realloc(buf, cap * 2);
      if (!grown) {
        break;
      }
      buf = grown;
      cap *= 2;
    }
    ssize_t n = read(fd, buf + len, cap - len);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    len += (size_t)n;
  }
  close(fd);

  size_t entry_len = strlen(entry);
  bool found = false;
  size_t pos = 0;
  while (pos < len) {
    const char *rec = buf + pos;
    size_t rec_len = strnlen(rec, len - pos);
    if (rec_len == entry_len && memcmp(rec, entry, entry_len) == 0) {
      found = true;
      break;
    }
    pos += rec_len + 1;
  }
  free(buf);
  return found;
}

static bool environ_matches(int pid, const void *ctx) {
  if (pid == (int)getpid()) {
    return false;
  }
  return environ_has_entry(pid, (const char *)ctx);
}

static bool find_wineserver(char *out, size_t out_len) {
  char proton[1024];
  char err[256];
  if (!wp_proton_bin(proton, sizeof(proton), err, sizeof(err))) {
    return false;
  }
  char *slash = strrchr(proton, '/');
  if (!slash) {
    return false;
  }
  *slash = '\0';

  static const char *const candidates[] = {"files/bin/wineserver",
                                           "dist/bin/wineserver"};
  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    int n = snprintf(out, out_len, "%s/%s", proton, candidates[i]);
    if (n > 0 && (size_t)n < out_len && access(out, X_OK) == 0) {
      return true;
    }
  }
  return false;
}

/* waits for our own child to exit. The SIGCHLD reaper thread may reap it
 * first, in which case waitpid reports ECHILD, which also means "gone". */
static bool wait_child_exit(pid_t pid, long timeout_ms) {
  for (long waited = 0;; waited += 50) {
    pid_t r = waitpid(pid, NULL, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) {
      return true;
    }
    if (waited >= timeout_ms) {
      return false;
    }
    sleep_ms(50);
  }
}

/* `wineserver -k` for the prefix: kills all of its clients (32-bit ones
 * included) and lets the server flush the registry before it exits. */
static void wineserver_kill(const char *compatdata) {
  char wineserver[1024];
  if (!find_wineserver(wineserver, sizeof(wineserver))) {
    printf("wineserver binary not found next to proton, skipping "
           "wineserver -k\n");
    return;
  }
  char prefix[1100];
  int n = snprintf(prefix, sizeof(prefix), "%s/pfx", compatdata);
  if (n <= 0 || (size_t)n >= sizeof(prefix)) {
    return;
  }

  pid_t pid = fork();
  if (pid < 0) {
    return;
  }
  if (pid == 0) {
    wp_reset_child_signals();
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        close(devnull);
      }
    }
    unsetenv("LD_PRELOAD");
    setenv("WINEPREFIX", prefix, 1);
    execl(wineserver, wineserver, "-k", (char *)NULL);
    _exit(127);
  }

  if (!wait_child_exit(pid, 5000)) {
    printf("wineserver -k did not return in time, killing it\n");
    kill(pid, SIGKILL);
    wait_child_exit(pid, 1000);
  }
}

void wp_terminate_wine_prefix(const char *reason) {
  char compatdata[768];
  char err[256];
  if (!wp_compatdata_dir(compatdata, sizeof(compatdata), err, sizeof(err))) {
    printf("cannot resolve wine prefix to terminate: %s\n", err);
    return;
  }

  char entry[1024];
  int n =
      snprintf(entry, sizeof(entry), "STEAM_COMPAT_DATA_PATH=%s", compatdata);
  if (n <= 0 || (size_t)n >= sizeof(entry)) {
    return;
  }

  wp_pid_list_t pids;
  scan_proc_pids(&pids, environ_matches, entry);
  if (pids.count == 0) {
    return;
  }
  printf("terminating %zu process(es) in wine prefix %s (%s)\n", pids.count,
         compatdata, reason);

  wineserver_kill(compatdata);

  /* give wineserver a moment to save state and exit on its own */
  for (int attempt = 0; attempt < 30; attempt++) {
    scan_proc_pids(&pids, environ_matches, entry);
    if (pids.count == 0) {
      return;
    }
    sleep_ms(100);
  }

  for (size_t i = 0; i < pids.count; i++) {
    int res = kill(pids.pids[i], SIGKILL);
    printf("wine prefix pid=%d still alive, SIGKILL -> %s\n", pids.pids[i],
           res == 0 ? "ok" : "failed");
  }
  for (int attempt = 0; attempt < 20; attempt++) {
    bool any_alive = false;
    for (size_t i = 0; i < pids.count; i++) {
      if (pid_alive(pids.pids[i])) {
        any_alive = true;
        break;
      }
    }
    if (!any_alive) {
      break;
    }
    sleep_ms(100);
  }
}
