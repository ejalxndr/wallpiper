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

#include "wallpiper/ctl_protocol.h"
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
#define WP_NATIVE_VIDEO_REPAUSE_MAX 3
#define WP_NATIVE_VIDEO_REPAUSE_GAP_POLLS 12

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

/* The video file Wallpaper Engine currently has open, if any. While a video
 * wallpaper is active (playing or paused), the renderer keeps it open. With
 * several open, the lexicographically first is used so the choice is stable. */
static bool find_open_video(int pid, char *out, size_t out_len) {
  char dir_path[64];
  snprintf(dir_path, sizeof(dir_path), "/proc/%d/fd", pid);
  DIR *dir = opendir(dir_path);
  if (!dir) {
    return false;
  }

  bool found = false;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (entry->d_name[0] == '.') {
      continue;
    }
    char link_path[64 + sizeof(entry->d_name)];
    snprintf(link_path, sizeof(link_path), "%s/%s", dir_path, entry->d_name);
    char target[1024];
    ssize_t n = readlink(link_path, target, sizeof(target) - 1);
    if (n <= 0) {
      continue;
    }
    target[n] = '\0';
    if (target[0] != '/' || !has_video_ext(target)) {
      continue;
    }
    struct stat st;
    if (stat(target, &st) != 0 || !S_ISREG(st.st_mode)) {
      continue;
    }
    if (!found || strcmp(target, out) < 0) {
      if ((size_t)n >= out_len) {
        continue;
      }
      memcpy(out, target, (size_t)n + 1);
      found = true;
    }
  }
  closedir(dir);
  return found;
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

/* returns false if the portal doesn't support native video at all */
static bool portal_video(const char *portal, const char *path, bool *ok) {
  wp_ctl_response_t resp;
  *ok = false;
  if (!wp_send_ctl_video_request(portal, path, &resp)) {
    return true; /* transient: portal unreachable, retry next change */
  }
  if (resp.tag == WP_CTL_RESPONSE_OK) {
    *ok = true;
    return true;
  }
  if (resp.tag == WP_CTL_RESPONSE_ERR) {
    printf("native video: portal declined (%s)\n", resp.err);
    /* "unrecognized command": an older or non-KDE portal */
    return strstr(resp.err, "unrecognized") == NULL;
  }
  return true;
}

static void *watch_main(void *arg) {
  (void)arg;

  char portal[64];
  pthread_mutex_lock(&g_mutex);
  snprintf(portal, sizeof(portal), "%s", g_portal);
  pthread_mutex_unlock(&g_mutex);

  /* reset leftovers from a previous daemon that died without cleanup */
  bool ok;
  if (!portal_video(portal, NULL, &ok)) {
    printf("native video: not supported by the %s portal, disabled\n", portal);
    return NULL;
  }

  char current[1024] = "";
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
    char video[1024] = "";
    if (renderers.count > 0) {
      find_open_video(renderers.pids[0], video, sizeof(video));
    }
    if (strcmp(video, current) == 0) {
      if (!we_paused || renderers.count == 0) {
        continue;
      }
      /* keep Wallpaper Engine paused while we play its video */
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
      if (cpu_samples == WP_NATIVE_VIDEO_CPU_WINDOW_POLLS + 1) {
        long long used = cpu_history[cpu_samples - 1] - cpu_history[0];
        long long window_ticks = (long long)ticks_per_sec *
                                 WP_NATIVE_VIDEO_CPU_WINDOW_POLLS *
                                 WP_NATIVE_VIDEO_POLL_MS / 1000;
        polls_since_pause++;
        bool busy =
            used * 100 > window_ticks * WP_NATIVE_VIDEO_RESUMED_CPU_PERCENT;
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
            printf("native video: wallpaper engine won't pause for this "
                   "video; leaving it running\n");
          }
        }
      }
      continue;
    }
    cpu_samples = 0;
    repause_attempts = 0;
    polls_since_pause = 0;

    if (video[0]) {
      printf("native video: playing %s\n", video);
      if (!portal_video(portal, video, &ok)) {
        printf("native video: not supported by the %s portal, disabled\n",
               portal);
        if (we_paused) {
          we_control("play");
        }
        return NULL;
      }
      if (!ok) {
        continue; /* retry on the next poll */
      }
      pthread_mutex_lock(&g_mutex);
      g_portal_playing = true;
      pthread_mutex_unlock(&g_mutex);
      /* Wallpaper Engine keeps the file open while paused, so this doesn't
       * flip the detection; pause again on every switch in case it resumed */
      we_control("pause");
      we_paused = true;
    } else {
      printf("native video: off\n");
      portal_video(portal, NULL, &ok);
      pthread_mutex_lock(&g_mutex);
      g_portal_playing = false;
      pthread_mutex_unlock(&g_mutex);
      if (we_paused && renderers.count > 0) {
        we_control("play");
      }
      we_paused = false;
    }
    snprintf(current, sizeof(current), "%s", video);
  }
  return NULL;
}

void wp_native_video_start(const char *portal_name) {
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
  pthread_mutex_lock(&g_mutex);
  bool playing = g_portal_playing;
  char portal[64];
  snprintf(portal, sizeof(portal), "%s", g_portal);
  g_portal_playing = false;
  pthread_mutex_unlock(&g_mutex);

  if (playing) {
    bool ok;
    portal_video(portal, NULL, &ok);
  }
}
