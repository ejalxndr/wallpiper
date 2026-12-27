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

#include "native_video.h"

#include "config.h"
#include "process.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "wallpiper/ctl_protocol.h"
#include "wallpiper/protocol.h"
#include "wallpiper/steam_paths.h"

#define WP_NATIVE_VIDEO_POLL_MS 500
/* While playing natively, Wallpaper Engine should be paused (~2-3% CPU). It
 * resumes on its own in some cases (e.g. after a fullscreen app closes), so
 * re-pause it when it's been this busy over the window below. */
#define WP_NATIVE_VIDEO_RESUMED_CPU_PERCENT 40
#define WP_NATIVE_VIDEO_CPU_WINDOW_POLLS 4
/* Some videos can't be paused at all (Wallpaper Engine's Media Foundation
 * thread is saturated and never processes the command); don't keep spawning
 * control clients for those. */
#define WP_NATIVE_VIDEO_REPAUSE_MAX 5
#define WP_NATIVE_VIDEO_REPAUSE_GAP_POLLS 8

static const char *const k_video_exts[] = {".mp4", ".m4v", ".webm", ".mkv",
                                           ".mov", ".avi", ".wmv"};

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_portal[64];
static bool g_portal_playing;

static void sleep_ms(long ms) {
  struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

/* total user+system CPU time of a process, in clock ticks */
static long long cpu_ticks(int pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/stat", pid);
  FILE *f = fopen(path, "r");
  if (!f) {
    return -1;
  }
  char buf[1024];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  /* fields after the parenthesised comm, which may contain spaces */
  const char *p = strrchr(buf, ')');
  if (!p) {
    return -1;
  }
  unsigned long long utime = 0, stime = 0;
  if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu",
             &utime, &stime) != 2) {
    return -1;
  }
  return (long long)(utime + stime);
}

static bool has_video_ext(const char *path) {
  const char *dot = strrchr(path, '.');
  if (!dot || strchr(dot, '/')) {
    return false;
  }
  for (size_t i = 0; i < sizeof(k_video_exts) / sizeof(k_video_exts[0]); i++) {
    if (strcasecmp(dot, k_video_exts[i]) == 0) {
      return true;
    }
  }
  return false;
}

#define WP_MAX_OPEN_FILES 128
#define WP_PATH_MAX 1024

typedef struct {
  int count;
  char paths[WP_MAX_OPEN_FILES][WP_PATH_MAX];
} open_files_t;

/* regular files the renderer has open (absolute paths) */
static void collect_open_files(int pid, open_files_t *out) {
  out->count = 0;
  char dir_path[64];
  snprintf(dir_path, sizeof(dir_path), "/proc/%d/fd", pid);
  DIR *dir = opendir(dir_path);
  if (!dir) {
    return;
  }
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL && out->count < WP_MAX_OPEN_FILES) {
    if (entry->d_name[0] == '.') {
      continue;
    }
    char link_path[64 + sizeof(entry->d_name)];
    snprintf(link_path, sizeof(link_path), "%s/%s", dir_path, entry->d_name);
    char *target = out->paths[out->count];
    ssize_t n = readlink(link_path, target, WP_PATH_MAX - 1);
    if (n <= 0) {
      continue;
    }
    target[n] = '\0';
    if (target[0] == '/') {
      out->count++;
    }
  }
  closedir(dir);
}

static bool is_video_file(const char *path) {
  struct stat st;
  return has_video_ext(path) && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* "Z:\\home\\x\\y" or "Z:/home/x/y" -> "/home/x/y" */
static bool windows_to_unix_path(const char *in, char *out, size_t out_len) {
  if (!in || (in[0] != 'Z' && in[0] != 'z') || in[1] != ':') {
    return false;
  }
  size_t n = strlen(in + 2);
  if (n == 0 || n >= out_len) {
    return false;
  }
  for (size_t i = 0; i <= n; i++) {
    char c = in[2 + i];
    out[i] = c == '\\' ? '/' : c;
  }
  return out[0] == '/';
}

static char *read_file(const char *path, size_t max) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return NULL;
  }
  char *buf = malloc(max + 1);
  size_t len = buf ? fread(buf, 1, max, f) : 0;
  fclose(f);
  if (buf) {
    buf[len] = '\0';
  }
  return buf;
}

/* true if both paths are in the same directory */
static bool same_dir(const char *a, const char *b) {
  const char *sa = strrchr(a, '/');
  const char *sb = strrchr(b, '/');
  return sa && sb && sa - a == sb - b && strncmp(a, b, (size_t)(sa - a)) == 0;
}

/* video file of the wallpaper whose main file is `file`, from the
 * project.json next to it; "" if it isn't a video wallpaper */
static void wallpaper_video(const char *file, char *out, size_t out_len) {
  out[0] = '\0';
  const char *slash = strrchr(file, '/');
  if (!slash) {
    return;
  }
  int dir_len = (int)(slash - file);
  char project_json[WP_PATH_MAX];
  int n = snprintf(project_json, sizeof(project_json), "%.*s/project.json",
                   dir_len, file);
  if (n <= 0 || (size_t)n >= sizeof(project_json)) {
    return;
  }
  char *text = read_file(project_json, 1u << 20);
  cJSON *root = text ? cJSON_Parse(text) : NULL;
  free(text);
  if (!root) {
    return;
  }
  const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
  const cJSON *video = cJSON_GetObjectItemCaseSensitive(root, "file");
  if (cJSON_IsString(type) && strcasecmp(type->valuestring, "video") == 0 &&
      cJSON_IsString(video) && video->valuestring[0] &&
      !strstr(video->valuestring, "..")) {
    char path[WP_PATH_MAX];
    n = snprintf(path, sizeof(path), "%.*s/%s", dir_len, file,
                 video->valuestring);
    if (n > 0 && (size_t)n < sizeof(path) && (size_t)n < out_len &&
        is_video_file(path)) {
      memcpy(out, path, (size_t)n + 1);
    }
  }
  cJSON_Delete(root);
}

/*
 * Which wallpaper Wallpaper Engine loaded last, as reported by the dwmapi
 * shim (the project.json it opens on every load, see
 * loader/coff/wallpaper_tracker.c). It tells which profile in config.json
 * is active and when to re-read it. Open files alone aren't enough: picking
 * a wallpaper while Wallpaper Engine is paused leaves the old video open,
 * and scenes aren't kept open at all.
 */
typedef struct {
  bool known;
  struct timespec mtime;
  char project[WP_PATH_MAX];
} report_t;

/* true if a new report arrived */
static bool refresh_report(report_t *rep) {
  char path[1024];
  struct stat st;
  if (!wp_wallpaper_report_path(path, sizeof(path)) || stat(path, &st) != 0) {
    return false;
  }
  if (rep->known && st.st_mtim.tv_sec == rep->mtime.tv_sec &&
      st.st_mtim.tv_nsec == rep->mtime.tv_nsec) {
    return false;
  }
  char *text = read_file(path, WP_PATH_MAX);
  if (!text) {
    return false;
  }
  text[strcspn(text, "\r\n")] = '\0';
  bool ok = windows_to_unix_path(text, rep->project, sizeof(rep->project));
  free(text);
  if (ok) {
    rep->known = true;
    rep->mtime = st.st_mtim;
  }
  return ok;
}

/*
 * What every monitor of the active profile should show, from config.json.
 * Each profile (the Steam account, or "steamuser") selects a wallpaper per
 * monitor ("MonitorN") and records the monitors' layout in "monitormap".
 */
#define WP_MAX_MONITORS 8
#define WP_DEFAULT_VIDEO_VOLUME 50

typedef struct {
  wp_ctl_video_monitor_t monitor;
  char video[WP_PATH_MAX]; /* "" if this monitor's wallpaper isn't a video */
  wp_ctl_video_settings_t settings;
} monitor_state_t;

typedef struct {
  int count;
  monitor_state_t monitors[WP_MAX_MONITORS];
} desired_t;

static void copy_rule(const cJSON *user, const char *key, char *out,
                      size_t out_len) {
  const cJSON *value = cJSON_GetObjectItemCaseSensitive(user, key);
  const char *rule = cJSON_IsString(value) ? value->valuestring : "run";
  if (strcmp(rule, "pause") != 0 && strcmp(rule, "stop") != 0 &&
      strcmp(rule, "mute") != 0) {
    rule = "run";
  }
  snprintf(out, out_len, "%s", rule);
}

/* "Monitor3" -> 3 */
static int monitor_index(const char *key) {
  if (!key || strncmp(key, "Monitor", 7) != 0 || !key[7]) {
    return -1;
  }
  char *end = NULL;
  long index = strtol(key + 7, &end, 10);
  return (*end || index < 0 || index >= 64) ? -1 : (int)index;
}

/* grid cell of a monitor, from the profile's monitormap */
static void monitor_cell(const cJSON *user, wp_ctl_video_monitor_t *monitor) {
  monitor->col = monitor->index;
  monitor->row = 0;
  const cJSON *map = cJSON_GetObjectItemCaseSensitive(user, "monitormap");
  for (const cJSON *entry = map ? map->child : NULL; entry;
       entry = entry->next) {
    const cJSON *location = cJSON_GetObjectItemCaseSensitive(entry, "location");
    const cJSON *absx = cJSON_GetObjectItemCaseSensitive(entry, "absx");
    const cJSON *absy = cJSON_GetObjectItemCaseSensitive(entry, "absy");
    if (cJSON_IsNumber(location) && location->valueint == monitor->index &&
        cJSON_IsNumber(absx) && cJSON_IsNumber(absy) && absx->valueint >= 0 &&
        absx->valueint < 64 && absy->valueint >= 0 && absy->valueint < 64) {
      monitor->col = absx->valueint;
      monitor->row = absy->valueint;
      return;
    }
  }
}

static void profile_monitors(const cJSON *profile, desired_t *out) {
  const cJSON *general = cJSON_GetObjectItemCaseSensitive(profile, "general");
  const cJSON *user = cJSON_GetObjectItemCaseSensitive(general, "user");
  const cJSON *selected = cJSON_GetObjectItemCaseSensitive(
      cJSON_GetObjectItemCaseSensitive(general, "wallpaperconfig"),
      "selectedwallpapers");
  const cJSON *wproperties =
      cJSON_GetObjectItemCaseSensitive(profile, "wproperties");
  bool audio =
      cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(user, "videoaudiooutput"));

  out->count = 0;
  for (const cJSON *entry = selected ? selected->child : NULL;
       entry && out->count < WP_MAX_MONITORS; entry = entry->next) {
    int index = monitor_index(entry->string);
    const cJSON *file = cJSON_GetObjectItemCaseSensitive(entry, "file");
    char file_path[WP_PATH_MAX];
    if (index < 0 || !cJSON_IsString(file) ||
        !windows_to_unix_path(file->valuestring, file_path,
                              sizeof(file_path))) {
      continue;
    }
    monitor_state_t *m = &out->monitors[out->count++];
    memset(m, 0, sizeof(*m));
    m->monitor.index = index;
    monitor_cell(user, &m->monitor);
    wallpaper_video(file_path, m->video, sizeof(m->video));

    copy_rule(user, "playbackfullscreen", m->settings.fullscreen,
              sizeof(m->settings.fullscreen));
    copy_rule(user, "playbackmaximized", m->settings.maximized,
              sizeof(m->settings.maximized));
    copy_rule(user, "playbackfocus", m->settings.focus,
              sizeof(m->settings.focus));
    /* audio only plays when "video audio output" is enabled; the volume is a
     * per-wallpaper, per-monitor property */
    m->settings.volume = 0;
    if (audio) {
      const cJSON *value = cJSON_GetObjectItemCaseSensitive(
          cJSON_GetObjectItemCaseSensitive(
              cJSON_GetObjectItemCaseSensitive(wproperties, file->valuestring),
              entry->string),
          "volume");
      m->settings.volume = cJSON_IsNumber(value) && value->valuedouble >= 0 &&
                                   value->valuedouble <= 100
                               ? (int)(value->valuedouble + 0.5)
                               : WP_DEFAULT_VIDEO_VOLUME;
    }
  }
}

/* does any monitor of this profile select a file in `dir_of`'s directory,
 * or (when `open` is given) a video Wallpaper Engine has open */
static bool profile_matches(const cJSON *profile, const char *dir_of,
                            const open_files_t *open) {
  const cJSON *selected = cJSON_GetObjectItemCaseSensitive(
      cJSON_GetObjectItemCaseSensitive(
          cJSON_GetObjectItemCaseSensitive(profile, "general"),
          "wallpaperconfig"),
      "selectedwallpapers");
  for (const cJSON *entry = selected ? selected->child : NULL; entry;
       entry = entry->next) {
    const cJSON *file = cJSON_GetObjectItemCaseSensitive(entry, "file");
    char file_path[WP_PATH_MAX];
    if (!cJSON_IsString(file) ||
        !windows_to_unix_path(file->valuestring, file_path,
                              sizeof(file_path))) {
      continue;
    }
    if (dir_of && same_dir(file_path, dir_of)) {
      return true;
    }
    if (open) {
      char video[WP_PATH_MAX];
      wallpaper_video(file_path, video, sizeof(video));
      for (int i = 0; video[0] && i < open->count; i++) {
        if (strcmp(open->paths[i], video) == 0) {
          return true;
        }
      }
    }
  }
  return false;
}

/* Fills `out` for the active profile. Returns false if config.json doesn't
 * reflect the reported wallpaper yet (it's written with a delay). */
static bool compute_desired(const report_t *report, const open_files_t *open,
                            desired_t *out) {
  out->count = 0;
  char path[1024];
  char err[256];
  if (!wp_we_config_path(path, sizeof(path), err, sizeof(err))) {
    return true;
  }
  char *text = read_file(path, 16u << 20);
  cJSON *root = text ? cJSON_Parse(text) : NULL;
  free(text);
  if (!root) {
    return false; /* mid-write */
  }

  const cJSON *active = NULL;
  for (const cJSON *profile = root->child; profile && !active;
       profile = profile->next) {
    if (cJSON_IsObject(profile) &&
        profile_matches(profile, report->known ? report->project : NULL,
                        report->known ? NULL : open)) {
      active = profile;
    }
  }
  bool settled = active || !report->known;
  if (active) {
    profile_monitors(active, out);
  }
  cJSON_Delete(root);
  return settled;
}

static bool any_video(const desired_t *d) {
  for (int i = 0; i < d->count; i++) {
    if (d->monitors[i].video[0]) {
      return true;
    }
  }
  return false;
}

static bool all_video(const desired_t *d) {
  for (int i = 0; i < d->count; i++) {
    if (!d->monitors[i].video[0]) {
      return false;
    }
  }
  return d->count > 0;
}

static const monitor_state_t *find_monitor(const desired_t *d, int index) {
  for (int i = 0; i < d->count; i++) {
    if (d->monitors[i].monitor.index == index) {
      return &d->monitors[i];
    }
  }
  return NULL;
}

/* Tells the dwmapi shim whether video wallpapers are played natively, so it
 * silences Wallpaper Engine's own copy of their audio. */
static void set_native_video_flag(bool on) {
  char path[1024];
  if (!wp_native_video_flag_path(path, sizeof(path))) {
    return;
  }
  if (!on) {
    unlink(path);
    return;
  }
  int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  if (fd >= 0) {
    close(fd);
  }
}

/* Runs `wallpiperctl <command>` (pause/play), which forwards it to Wallpaper
 * Engine inside its Wine prefix. */
static void we_control(const char *command) {
  char install_dir[1024];
  if (!wp_install_dir(install_dir, sizeof(install_dir))) {
    return;
  }
  char ctl[1100];
  snprintf(ctl, sizeof(ctl), "%s/wallpiperctl", install_dir);

  pid_t pid = fork();
  if (pid < 0) {
    return;
  }
  if (pid == 0) {
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        close(devnull);
      }
    }
    execl(ctl, ctl, command, (char *)NULL);
    _exit(127);
  }

  /* the daemon's SIGCHLD reaper may collect the child first (ECHILD) */
  for (int waited = 0; waited < 15000; waited += 50) {
    pid_t r = waitpid(pid, NULL, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) {
      return;
    }
    sleep_ms(50);
  }
  printf("native video: wallpiperctl %s timed out\n", command);
  kill(pid, SIGKILL);
}

typedef enum {
  WP_PORTAL_ACCEPTED,
  WP_PORTAL_REJECTED,
  WP_PORTAL_UNREACHABLE,
  WP_PORTAL_UNSUPPORTED,
} portal_result_t;

static portal_result_t portal_result(bool sent, const wp_ctl_response_t *resp) {
  if (!sent) {
    return WP_PORTAL_UNREACHABLE;
  }
  if (resp->tag != WP_CTL_RESPONSE_ERR) {
    return WP_PORTAL_ACCEPTED;
  }
  if (strstr(resp->err, "not ready")) {
    return WP_PORTAL_UNREACHABLE;
  }
  printf("native video: portal declined (%s)\n", resp->err);
  if (strstr(resp->err, "unrecognized")) {
    return WP_PORTAL_UNSUPPORTED;
  }
  return WP_PORTAL_REJECTED;
}

typedef struct {
  dev_t dev;
  ino_t ino;
  struct timespec ctime;
} portal_id_t;

static bool read_portal_id(const char *portal, portal_id_t *out) {
  char path[256];
  struct stat st;
  if (!wp_ctl_socket_path(portal, path, sizeof(path)) || stat(path, &st) != 0) {
    return false;
  }
  out->dev = st.st_dev;
  out->ino = st.st_ino;
  out->ctime = st.st_ctim;
  return true;
}

static bool same_portal(const portal_id_t *a, const portal_id_t *b) {
  return a->dev == b->dev && a->ino == b->ino &&
         a->ctime.tv_sec == b->ctime.tv_sec &&
         a->ctime.tv_nsec == b->ctime.tv_nsec;
}

static portal_result_t apply(const char *portal, desired_t *current,
                             const desired_t *desired) {
  wp_ctl_response_t resp;
  portal_result_t overall = WP_PORTAL_ACCEPTED;

  /* monitors that stopped showing a video */
  for (int i = 0; i < current->count; i++) {
    monitor_state_t *was = &current->monitors[i];
    const monitor_state_t *now = find_monitor(desired, was->monitor.index);
    if (!was->video[0] ||
        (now && now->video[0] &&
         memcmp(&now->monitor, &was->monitor, sizeof(was->monitor)) == 0)) {
      continue;
    }
    printf("native video: monitor %d off\n", was->monitor.index);
    bool sent = wp_send_ctl_video_off(portal, &was->monitor, &resp);
    portal_result_t result = portal_result(sent, &resp);
    if (result == WP_PORTAL_UNREACHABLE || result == WP_PORTAL_UNSUPPORTED) {
      return result;
    }
    was->video[0] = '\0';
  }

  static desired_t applied;
  applied = *desired;
  for (int i = 0; i < applied.count; i++) {
    monitor_state_t *now = &applied.monitors[i];
    const monitor_state_t *was = find_monitor(current, now->monitor.index);
    if (!now->video[0]) {
      continue;
    }
    portal_result_t result = WP_PORTAL_ACCEPTED;
    bool same_video =
        was && memcmp(&now->monitor, &was->monitor, sizeof(now->monitor)) == 0 &&
        strcmp(now->video, was->video) == 0;
    if (!same_video) {
      printf("native video: monitor %d (cell %d,%d) playing %s\n",
             now->monitor.index, now->monitor.col, now->monitor.row,
             now->video);
      bool sent =
          wp_send_ctl_video_play(portal, &now->monitor, now->video, &resp);
      result = portal_result(sent, &resp);
    }
    if (result == WP_PORTAL_ACCEPTED &&
        (!same_video ||
         memcmp(&now->settings, &was->settings, sizeof(now->settings)) != 0)) {
      bool sent = wp_send_ctl_video_settings(portal, &now->monitor,
                                             &now->settings, &resp);
      result = portal_result(sent, &resp);
      if (result == WP_PORTAL_ACCEPTED) {
        printf("native video: monitor %d volume %d, fullscreen=%s "
               "maximized=%s focus=%s\n",
               now->monitor.index, now->settings.volume,
               now->settings.fullscreen, now->settings.maximized,
               now->settings.focus);
      }
    }
    if (result == WP_PORTAL_UNREACHABLE || result == WP_PORTAL_UNSUPPORTED) {
      return result;
    }
    if (result == WP_PORTAL_REJECTED) {
      wp_send_ctl_video_off(portal, &now->monitor, &resp);
      now->video[0] = '\0';
      overall = WP_PORTAL_REJECTED;
    }
  }
  *current = applied;
  return overall;
}

static void *watch_main(void *arg) {
  (void)arg;

  char portal[64];
  pthread_mutex_lock(&g_mutex);
  snprintf(portal, sizeof(portal), "%s", g_portal);
  pthread_mutex_unlock(&g_mutex);

  /* reset leftovers from a previous daemon that died without cleanup */
  portal_id_t portal_id = {0};
  read_portal_id(portal, &portal_id);
  wp_ctl_response_t resp;
  bool sent = wp_send_ctl_video_off(portal, NULL, &resp);
  if (portal_result(sent, &resp) == WP_PORTAL_UNSUPPORTED) {
    printf("native video: not supported by the %s portal, disabled\n", portal);
    return NULL;
  }
  set_native_video_flag(true);

  static desired_t current, desired;
  static report_t report;
  static open_files_t files;
  struct timespec config_mtime = {0};
  bool pending = true; /* re-evaluate on the next poll */
  unsigned long open_videos_sig = 0;
  int pending_polls = 0;
  int retry_wait = 0;
  int retry_gap = 1;
  bool we_paused = false;

  long ticks_per_sec = sysconf(_SC_CLK_TCK);
  long long cpu_history[WP_NATIVE_VIDEO_CPU_WINDOW_POLLS + 1];
  int cpu_samples = 0;
  int cpu_pid = -1;
  int repause_attempts = 0;
  int polls_since_pause = 0;

  for (;;) {
    sleep_ms(WP_NATIVE_VIDEO_POLL_MS);

    wp_pid_list_t renderers;
    wp_find_renderer_pids(&renderers);
    if (renderers.count == 0) {
      continue;
    }

    portal_id_t id;
    if (read_portal_id(portal, &id) && !same_portal(&id, &portal_id)) {
      printf("native video: portal restarted, sending it the videos again\n");
      portal_id = id;
      current.count = 0;
      pending = true;
      retry_wait = 0;
      retry_gap = 1;
    }
    if (refresh_report(&report)) {
      pending = true;
      pending_polls = 0;
    }
    char config_path[1024];
    char config_err[256];
    struct stat config_st;
    if (wp_we_config_path(config_path, sizeof(config_path), config_err,
                          sizeof(config_err)) &&
        stat(config_path, &config_st) == 0 &&
        (config_st.st_mtim.tv_sec != config_mtime.tv_sec ||
         config_st.st_mtim.tv_nsec != config_mtime.tv_nsec)) {
      config_mtime = config_st.st_mtim;
      pending = true;
    }
    if (!report.known) {
      /* before the first report (or with an older shim), find the active
       * profile by the video Wallpaper Engine has open; re-evaluate when
       * the set of open videos changes */
      collect_open_files(renderers.pids[0], &files);
      unsigned long sig = 5381;
      for (int i = 0; i < files.count; i++) {
        if (!has_video_ext(files.paths[i])) {
          continue;
        }
        for (const char *c = files.paths[i]; *c; c++) {
          sig = sig * 33 + (unsigned char)*c;
        }
      }
      if (sig != open_videos_sig) {
        open_videos_sig = sig;
        pending = true;
      }
    }

    if (retry_wait > 0) {
      retry_wait--;
    }
    if (pending && retry_wait == 0) {
      /* config.json is written a little after a wallpaper loads; keep
       * re-reading it until it reflects the reported one */
      bool settled = compute_desired(&report, &files, &desired);
      if (settled || ++pending_polls > 60) {
        pending = false;
        pending_polls = 0;
        portal_result_t result = apply(portal, &current, &desired);
        if (result == WP_PORTAL_UNSUPPORTED) {
          printf("native video: not supported by the %s portal, disabled\n",
                 portal);
          set_native_video_flag(false);
          if (we_paused) {
            we_control("play");
          }
          return NULL;
        }
        if (result == WP_PORTAL_UNREACHABLE) {
          pending = true;
          retry_wait = retry_gap;
          retry_gap = retry_gap < 16 ? retry_gap * 2 : 16;
          continue;
        }
        retry_gap = 1;
        bool playing = any_video(&current);
        pthread_mutex_lock(&g_mutex);
        g_portal_playing = playing;
        pthread_mutex_unlock(&g_mutex);
        set_native_video_flag(playing || result != WP_PORTAL_REJECTED);

        /* Wallpaper Engine is only paused while every monitor shows a video
         * (played natively); otherwise it still has wallpapers to render */
        bool want_paused = all_video(&current);
        if (want_paused != we_paused) {
          we_control(want_paused ? "pause" : "play");
          we_paused = want_paused;
          cpu_samples = 0;
          repause_attempts = 0;
          /* the pause sent on a switch often lands while Wallpaper Engine is
           * still loading the video and gets lost; allow the first retry as
           * soon as the CPU window has filled */
          polls_since_pause = WP_NATIVE_VIDEO_REPAUSE_GAP_POLLS;
        }
      }
    }

    if (!we_paused) {
      continue;
    }
    /* keep Wallpaper Engine paused while we play its videos */
    int pid = renderers.pids[0];
    long long ticks = cpu_ticks(pid);
    if (ticks < 0) {
      continue;
    }
    if (pid != cpu_pid) {
      cpu_pid = pid;
      cpu_samples = 0;
    }
    if (cpu_samples == WP_NATIVE_VIDEO_CPU_WINDOW_POLLS + 1) {
      memmove(cpu_history, cpu_history + 1,
              WP_NATIVE_VIDEO_CPU_WINDOW_POLLS * sizeof(cpu_history[0]));
      cpu_samples--;
    }
    cpu_history[cpu_samples++] = ticks;
    if (cpu_samples < WP_NATIVE_VIDEO_CPU_WINDOW_POLLS + 1) {
      continue;
    }
    long long used = cpu_history[cpu_samples - 1] - cpu_history[0];
    long long window_ticks = (long long)ticks_per_sec *
                             WP_NATIVE_VIDEO_CPU_WINDOW_POLLS *
                             WP_NATIVE_VIDEO_POLL_MS / 1000;
    polls_since_pause++;
    bool busy = used * 100 > window_ticks * WP_NATIVE_VIDEO_RESUMED_CPU_PERCENT;
    if (!busy) {
      /* paused; a later self-resume gets a fresh set of attempts */
      repause_attempts = 0;
    } else if (repause_attempts < WP_NATIVE_VIDEO_REPAUSE_MAX &&
               polls_since_pause >= WP_NATIVE_VIDEO_REPAUSE_GAP_POLLS) {
      printf("native video: wallpaper engine is busy, pausing again\n");
      we_control("pause");
      repause_attempts++;
      polls_since_pause = 0;
      cpu_samples = 0;
      if (repause_attempts == WP_NATIVE_VIDEO_REPAUSE_MAX) {
        printf("native video: wallpaper engine won't pause; leaving it "
               "running\n");
      }
    }
  }
  return NULL;
}

void wp_native_video_start(const char *portal_name) {
  /* set once the portal confirms it plays videos */
  set_native_video_flag(false);
  const char *env = getenv("WALLPIPER_NATIVE_VIDEO");
  if (env && strcmp(env, "0") == 0) {
    printf("native video: disabled by WALLPIPER_NATIVE_VIDEO=0\n");
    return;
  }

  pthread_mutex_lock(&g_mutex);
  snprintf(g_portal, sizeof(g_portal), "%s", portal_name);
  pthread_mutex_unlock(&g_mutex);

  pthread_t thread;
  if (pthread_create(&thread, NULL, watch_main, NULL) != 0) {
    printf("native video: failed to start watcher\n");
    return;
  }
  pthread_detach(thread);
}

void wp_native_video_stop(void) {
  set_native_video_flag(false);
  pthread_mutex_lock(&g_mutex);
  bool playing = g_portal_playing;
  char portal[64];
  snprintf(portal, sizeof(portal), "%s", g_portal);
  g_portal_playing = false;
  pthread_mutex_unlock(&g_mutex);

  if (playing) {
    wp_ctl_response_t resp;
    wp_send_ctl_video_off(portal, NULL, &resp);
  }
}
