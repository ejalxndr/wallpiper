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

#include "renderer.h"

#include "color_scheme.h"
#include "config.h"
#include "dwmapi_shim.h"
#include "fonts.h"
#include "portal.h"
#include "process.h"
#include "signals.h"
#include "vk_layer.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wallpiper/fsutil.h"
#include "wallpiper/protocol.h"
#include "wallpiper/steam_paths.h"

static bool ensure_compatdata_dir(char *out, size_t out_len) {
  char err[256];
  if (!wp_compatdata_dir(out, out_len, err, sizeof(err))) {
    return false;
  }
  if (!wp_mkdir_p(out)) {
    printf("failed to create compatdata dir %s\n", out);
  }
  return true;
}

static void set_proton_env(const char *compatdata) {
  char steam_root[768];
  char err[256];
  if (wp_steam_root(steam_root, sizeof(steam_root), err, sizeof(err))) {
    setenv("STEAM_COMPAT_CLIENT_INSTALL_PATH", steam_root, 1);
  }
  setenv("STEAM_COMPAT_DATA_PATH", compatdata, 1);
  setenv("SteamAppId", WALLPAPER_ENGINE_APP_ID, 1);
  setenv("SteamGameId", WALLPAPER_ENGINE_APP_ID, 1);
}

/*
 * Wallpaper Engine's "start with Windows (high priority)" option installs an
 * auto-start Windows service whose ImagePath launches WE itself, typically
 * the 32-bit wallpaper32.exe. Under Wine, services.exe starts it every time
 * the prefix boots, racing the wallpaper64.exe we launch for WE's
 * single-instance lock. When the service's instance wins, our wallpaper64.exe
 * hands off and exits, and the surviving 32-bit renderer can't load our
 * 64-bit capture layer: black wallpaper. wallpiperd is the launcher here, so
 * the service is disabled. Must only run while the prefix's wineserver is
 * down (it rewrites system.reg on disk).
 */
#define WE_SERVICE_KEY                                                         \
  "[System\\\\ControlSet001\\\\Services\\\\Wallpaper Engine Service]"
#define SERVICE_START_PREFIX "\"Start\"=dword:"
#define SERVICE_START_DISABLED "\"Start\"=dword:00000004"

static void disable_we_service_autostart(const char *compatdata) {
  char reg_path[1024];
  int n = snprintf(reg_path, sizeof(reg_path), "%s/pfx/system.reg", compatdata);
  if (n <= 0 || (size_t)n >= sizeof(reg_path)) {
    return;
  }

  FILE *f = fopen(reg_path, "rb");
  if (!f) {
    return;
  }
  struct stat st;
  if (fstat(fileno(f), &st) != 0 || st.st_size <= 0) {
    fclose(f);
    return;
  }
  size_t len = (size_t)st.st_size;
  char *buf = malloc(len + 1);
  if (!buf) {
    fclose(f);
    return;
  }
  size_t got = fread(buf, 1, len, f);
  fclose(f);
  if (got != len) {
    free(buf);
    return;
  }
  buf[len] = '\0';

  /* locate the service key at the start of a line */
  char *key = buf;
  for (;;) {
    key = strstr(key, WE_SERVICE_KEY);
    if (!key || key == buf || key[-1] == '\n') {
      break;
    }
    key++;
  }
  if (!key) {
    free(buf);
    return;
  }

  /* find "Start"=dword:XXXXXXXX inside this key's section */
  char *start_line = NULL;
  char *line = strchr(key, '\n');
  while (line) {
    line++;
    if (*line == '[' || *line == '\0') {
      break;
    }
    if (strncmp(line, SERVICE_START_PREFIX, strlen(SERVICE_START_PREFIX)) ==
        0) {
      start_line = line;
      break;
    }
    line = strchr(line, '\n');
  }
  if (!start_line ||
      (size_t)(buf + len - start_line) < strlen(SERVICE_START_DISABLED) ||
      strncmp(start_line, SERVICE_START_DISABLED,
              strlen(SERVICE_START_DISABLED)) == 0) {
    free(buf);
    return;
  }

  /* same-length replacement of the 8 hex digits */
  memcpy(start_line, SERVICE_START_DISABLED, strlen(SERVICE_START_DISABLED));

  char tmp_path[1100];
  snprintf(tmp_path, sizeof(tmp_path), "%s.wallpiper-tmp", reg_path);
  FILE *out = fopen(tmp_path, "wb");
  if (!out) {
    free(buf);
    return;
  }
  bool ok = fwrite(buf, 1, len, out) == len;
  ok = (fflush(out) == 0) && ok;
  ok = (fsync(fileno(out)) == 0) && ok;
  ok = (fclose(out) == 0) && ok;
  free(buf);
  if (ok) {
    chmod(tmp_path, st.st_mode & 07777);
    ok = rename(tmp_path, reg_path) == 0;
  }
  if (!ok) {
    unlink(tmp_path);
    printf("warning: failed to disable the Wallpaper Engine Service in %s\n",
           reg_path);
    return;
  }
  printf("disabled the auto-start \"Wallpaper Engine Service\" in the wine "
         "prefix: it launches a competing (32-bit) Wallpaper Engine instance "
         "that wallpiper cannot capture\n");
}

static bool renderer_pid_still_valid(int pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/comm", pid);
  FILE *f = fopen(path, "r");
  if (!f) {
    return false;
  }
  char comm[256];
  size_t n = fread(comm, 1, sizeof(comm) - 1, f);
  fclose(f);
  while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\r')) {
    n--;
  }
  comm[n] = '\0';
  return strcmp(comm, "wallpaper64.exe") == 0;
}

static bool wrapper_pid_still_valid(int pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/comm", pid);
  FILE *f = fopen(path, "r");
  if (!f) {
    return false;
  }
  char comm[256];
  size_t n = fread(comm, 1, sizeof(comm) - 1, f);
  fclose(f);
  while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\r')) {
    n--;
  }
  comm[n] = '\0';
  return strcmp(comm, "python3") == 0;
}

static bool read_tracked_wrapper_pid(int *out_pid) {
  char path[1024];
  if (!wp_wrapper_pid_path(path, sizeof(path))) {
    return false;
  }
  FILE *f = fopen(path, "r");
  if (!f) {
    return false;
  }
  char line[64];
  bool ok = false;
  if (fgets(line, sizeof(line), f)) {
    char *end = NULL;
    long pid = strtol(line, &end, 10);
    if (end != line && pid > 0) {
      *out_pid = (int)pid;
      ok = true;
    }
  }
  fclose(f);
  return ok;
}

static void write_tracked_wrapper_pid(int pid) {
  char path[1024];
  if (!wp_wrapper_pid_path(path, sizeof(path))) {
    return;
  }
  FILE *f = fopen(path, "w");
  if (!f) {
    return;
  }
  fprintf(f, "%d", pid);
  fclose(f);
}

static void read_tracked_renderer_pids(wp_pid_list_t *out) {
  out->count = 0;

  char path[1024];
  if (!wp_renderer_pid_path(path, sizeof(path))) {
    return;
  }
  FILE *f = fopen(path, "r");
  if (!f) {
    return;
  }

  char line[64];
  while (fgets(line, sizeof(line), f) &&
         out->count < sizeof(out->pids) / sizeof(out->pids[0])) {
    char *end = NULL;
    long pid = strtol(line, &end, 10);
    if (end != line && pid > 0) {
      out->pids[out->count++] = (int)pid;
    }
  }
  fclose(f);
}

static void write_tracked_renderer_pids(const wp_pid_list_t *pids) {
  char path[1024];
  if (!wp_renderer_pid_path(path, sizeof(path))) {
    return;
  }
  FILE *f = fopen(path, "w");
  if (!f) {
    return;
  }
  for (size_t i = 0; i < pids->count; i++) {
    fprintf(f, "%s%d", i == 0 ? "" : "\n", pids->pids[i]);
  }
  fclose(f);
}

static bool pid_list_contains(const wp_pid_list_t *list, int pid) {
  for (size_t i = 0; i < list->count; i++) {
    if (list->pids[i] == pid) {
      return true;
    }
  }
  return false;
}

static bool discover_new_renderer_pid(const wp_pid_list_t *pre_spawn,
                                      int *out_pid) {
  for (int attempt = 0; attempt < 100; attempt++) {
    wp_pid_list_t current;
    wp_find_renderer_pids(&current);
    for (size_t i = 0; i < current.count; i++) {
      if (!pid_list_contains(pre_spawn, current.pids[i])) {
        printf("tracking new renderer pid=%d\n", current.pids[i]);
        *out_pid = current.pids[i];
        return true;
      }
    }
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 250000000L};
    nanosleep(&ts, NULL);
  }
  printf("timed out waiting for new renderer process to appear\n");
  return false;
}

/*
 * The proton wrapper is our direct child and lives exactly as long as
 * Wallpaper Engine does. When it exits (the user picked "Quit" in the tray,
 * or closed WE's crash dialog), shut the daemon down through the regular
 * SIGTERM path so the portal is detached, the prefix is cleaned up and the
 * tray icon goes away, instead of idling with nothing to display.
 */
static void *wrapper_exit_watch_main(void *arg) {
  int pid = (int)(intptr_t)arg;

  int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
  if (pidfd >= 0) {
    struct pollfd pfd = {.fd = pidfd, .events = POLLIN};
    while (poll(&pfd, 1, -1) < 0 && errno == EINTR) {
    }
    close(pidfd);
  } else {
    /* pidfd unsupported: fall back to polling; the SIGCHLD reaper thread
     * reaps the wrapper, after which kill() reports ESRCH */
    while (kill(pid, 0) == 0 || errno != ESRCH) {
      sleep(1);
    }
  }

  printf("wallpaper engine exited (proton wrapper pid=%d), shutting down\n",
         pid);
  kill(getpid(), SIGTERM);
  return NULL;
}

static void watch_wrapper_exit(int pid) {
  pthread_t thread;
  if (pthread_create(&thread, NULL, wrapper_exit_watch_main,
                     (void *)(intptr_t)pid) != 0) {
    printf("failed to start wallpaper engine exit watcher\n");
    return;
  }
  pthread_detach(thread);
}

void wp_renderer_spawn(void) {
  printf("spawning wallpaper-engine...\n");

  int old_wrapper_pid;
  bool have_old_wrapper = read_tracked_wrapper_pid(&old_wrapper_pid) &&
                          wrapper_pid_still_valid(old_wrapper_pid);

  wp_pid_list_t pending_renderers;
  read_tracked_renderer_pids(&pending_renderers);

  wp_pid_list_t pre_spawn_renderers;
  wp_find_renderer_pids(&pre_spawn_renderers);

  /* a report from a previous session would describe the wrong wallpaper */
  char report_path[1024];
  if (wp_wallpaper_report_path(report_path, sizeof(report_path))) {
    unlink(report_path);
  }
  char window_state_stale[1024];
  if (wp_window_state_path(window_state_stale, sizeof(window_state_stale))) {
    unlink(window_state_stale);
  }

  int logfd =
      open("/tmp/wallpiperd-renderer.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (logfd < 0) {
    printf("failed to create renderer logfile\n");
    return;
  }

  char proton[1024];
  char err[256];
  if (!wp_proton_bin(proton, sizeof(proton), err, sizeof(err))) {
    printf("failed to spawn: %s\n", err);
    close(logfd);
    return;
  }
  if (!wp_we_sync_distribution(err, sizeof(err))) {
    printf("warning: %s\n", err);
  }
  if (!wp_we_ensure_default_config(err, sizeof(err))) {
    printf("warning: %s\n", err);
  }

  /* Wallpaper Engine draws its tray icon for the Windows taskbar theme, which
   * Wine leaves at light (a black icon); match the desktop's color scheme */
  wp_color_scheme_t color_scheme = wp_desktop_color_scheme();

  uint32_t render_major = 0, render_minor = 0;
  bool have_render_node =
      wp_portal_current_render_node(&render_major, &render_minor);

  const char *capture_node = getenv("WALLPIPER_CAPTURE_RENDER_NODE");
  if (capture_node && capture_node[0]) {
    printf("renderer gpu: render node %s (WALLPIPER_CAPTURE_RENDER_NODE)\n",
           capture_node);
  } else {
    const char *gpu_mode = getenv("WALLPIPER_GPU");
    printf("renderer gpu: %s\n",
           (gpu_mode && gpu_mode[0]) ? gpu_mode : "portal (default)");
  }

  char we_exe[1024];
  if (!wp_we_exe(we_exe, sizeof(we_exe), err, sizeof(err))) {
    printf("failed to spawn: %s\n", err);
    close(logfd);
    return;
  }
  char compatdata[768];
  if (!ensure_compatdata_dir(compatdata, sizeof(compatdata))) {
    close(logfd);
    return;
  }

  pid_t pid = fork();
  if (pid < 0) {
    printf("failed to spawn: fork failed\n");
    close(logfd);
    return;
  }

  if (pid == 0) {
    dup2(logfd, STDOUT_FILENO);
    dup2(logfd, STDERR_FILENO);
    close(logfd);
    setpgid(0, 0);
    wp_reset_child_signals();

    set_proton_env(compatdata);
    wp_dwmapi_shim_wire_up();

    char preload[1024];
    if (wp_preload_path(preload, sizeof(preload))) {
      setenv("LD_PRELOAD", preload, 1);
    }

    char font_redirects[16384];
    if (wp_fonts_env_value(font_redirects, sizeof(font_redirects))) {
      setenv("WALLPIPER_FONT_REDIRECTS", font_redirects, 1);
    }

    char guardian_pid[16];
    snprintf(guardian_pid, sizeof(guardian_pid), "%d", (int)getppid());
    setenv("WALLPIPER_GUARDIAN_PID", guardian_pid, 1);

    char vk_layer_path[512];
    if (wp_vk_layer_path(vk_layer_path, sizeof(vk_layer_path))) {
      setenv("VK_ADD_LAYER_PATH", vk_layer_path, 1);
    }
    setenv("VK_INSTANCE_LAYERS", WP_VK_CAPTURE_LAYER_NAME, 1);

    if (have_render_node) {
      char render_node[32];
      snprintf(render_node, sizeof(render_node), "%u:%u", render_major,
               render_minor);
      setenv("WALLPIPER_PORTAL_RENDER_NODE", render_node, 1);
    }

    char portal_name[64];
    char perr[256];
    if (wp_portal_name(portal_name, sizeof(portal_name), perr, sizeof(perr))) {
      char ctl_socket[256];
      if (wp_ctl_socket_path(portal_name, ctl_socket, sizeof(ctl_socket))) {
        setenv("WALLPIPER_PORTAL_CTL_SOCKET", ctl_socket, 1);
      }
    }

    if (color_scheme != WP_COLOR_SCHEME_UNKNOWN) {
      /* an explicit WALLPIPER_SYSTEM_LIGHT_THEME wins */
      setenv("WALLPIPER_SYSTEM_LIGHT_THEME",
             color_scheme == WP_COLOR_SCHEME_DARK ? "0" : "1", 0);
    }

    char cursor_path[1024];
    if (wp_cursor_pos_path(cursor_path, sizeof(cursor_path))) {
      setenv("WALLPIPER_CURSOR_POS_FILE", cursor_path, 1);
    }

    char window_state_path[1024];
    if (wp_window_state_path(window_state_path, sizeof(window_state_path))) {
      setenv("WALLPIPER_WINDOW_STATE_FILE", window_state_path, 1);
    }

    char win_path[1024];
    char win_out[1030];
    if (wp_tray_icon_path(win_path, sizeof(win_path)) &&
        wp_to_windows_path(win_path, win_out, sizeof(win_out))) {
      setenv("WALLPIPER_TRAY_ICON_FILE", win_out, 1);
    }
    if (wp_tray_hires_icon_path(win_path, sizeof(win_path)) &&
        wp_to_windows_path(win_path, win_out, sizeof(win_out))) {
      setenv("WALLPIPER_TRAY_HIRES_ICON_FILE", win_out, 1);
    }
    if (wp_tray_click_path(win_path, sizeof(win_path)) &&
        wp_to_windows_path(win_path, win_out, sizeof(win_out))) {
      setenv("WALLPIPER_TRAY_CLICK_FILE", win_out, 1);
    }
    if (wp_menu_file_path(win_path, sizeof(win_path)) &&
        wp_to_windows_path(win_path, win_out, sizeof(win_out))) {
      setenv("WALLPIPER_MENU_FILE", win_out, 1);
    }
    if (wp_menu_command_path(win_path, sizeof(win_path)) &&
        wp_to_windows_path(win_path, win_out, sizeof(win_out))) {
      setenv("WALLPIPER_MENU_COMMAND_FILE", win_out, 1);
    }
    if (wp_wallpaper_report_path(win_path, sizeof(win_path)) &&
        wp_to_windows_path(win_path, win_out, sizeof(win_out))) {
      setenv("WALLPIPER_WALLPAPER_FILE", win_out, 1);
    }
    if (wp_native_video_flag_path(win_path, sizeof(win_path)) &&
        wp_to_windows_path(win_path, win_out, sizeof(win_out))) {
      setenv("WALLPIPER_NATIVE_VIDEO_FLAG", win_out, 1);
    }

    execl(proton, proton, "run", we_exe, (char *)NULL);
    _exit(127);
  }

  close(logfd);
  printf("spawned proton wrapper pid=%d\n", (int)pid);
  write_tracked_wrapper_pid((int)pid);
  watch_wrapper_exit((int)pid);

  if (have_old_wrapper) {
    printf("cleaning up old proton wrapper pid=%d\n", old_wrapper_pid);
    wp_kill_pids_gracefully(&old_wrapper_pid, 1);
  }

  wp_pid_list_t still_valid_pending;
  still_valid_pending.count = 0;
  for (size_t i = 0; i < pending_renderers.count; i++) {
    if (renderer_pid_still_valid(pending_renderers.pids[i])) {
      still_valid_pending.pids[still_valid_pending.count++] =
          pending_renderers.pids[i];
    }
  }
  pending_renderers = still_valid_pending;

  if (pending_renderers.count > 0) {
    wp_pid_list_t pickers;
    wp_find_picker_pids(&pickers);
    if (pickers.count == 0) {
      printf("no picker session open, cleaning up deferred renderer pid(s)\n");
      wp_kill_pids_gracefully(pending_renderers.pids, pending_renderers.count);
      pending_renderers.count = 0;
    } else {
      printf("picker session open, deferring cleanup of renderer pid(s)\n");
    }
  }

  int new_pid;
  if (discover_new_renderer_pid(&pre_spawn_renderers, &new_pid)) {
    if (pending_renderers.count <
        sizeof(pending_renderers.pids) / sizeof(pending_renderers.pids[0])) {
      pending_renderers.pids[pending_renderers.count++] = new_pid;
    }
  }
  write_tracked_renderer_pids(&pending_renderers);
}

void wp_renderer_swap(void) {
  wp_pid_list_t existing;
  wp_find_renderer_pids(&existing);
  if (existing.count == 0) {
    /* a previous session that died without cleaning up (crash, SIGKILL,
     * logout) can leave Wallpaper Engine processes in the prefix; a fresh
     * launch would hand off to them instead of starting cleanly */
    wp_terminate_wine_prefix("stale session from a previous run");

    /* prefix is down now, so its registry can be safely edited on disk */
    char compatdata[768];
    char err[256];
    if (wp_compatdata_dir(compatdata, sizeof(compatdata), err, sizeof(err))) {
      disable_we_service_autostart(compatdata);
    }

    wp_renderer_spawn();
  }
}
