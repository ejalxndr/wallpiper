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

#include "cursor.h"
#include "pe_iat.h"
#include "progman.h"
#include "util.h"

#define SNARE_STATIC
#define SNARE_IMPLEMENTATION
#include "libsnare.h"

UINT64 g_tray_hwnd;

static DWORD WINAPI cursor_forward_thread(LPVOID param) {
  (void)param;
  debug_log("cursor_forward_thread: started");

  for (;;) {
    Sleep(16);

    HWND hwnd = (HWND)(ULONG_PTR)g_tray_hwnd;
    if (!hwnd) {
      continue;
    }

    POINT pt;
    if (!GetCursorPos(&pt)) {
      continue;
    }

    POINT client = pt;
    ScreenToClient(hwnd, &client);

    PostMessageW(hwnd, WM_MOUSEMOVE, 0,
                 MAKELPARAM((WORD)client.x, (WORD)client.y));
  }

  return 0;
}

static BOOL get_cursor_pos_file_path(char *out, DWORD out_len) {
  char unix_path[MAX_PATH];
  DWORD len = GetEnvironmentVariableA("WALLPIPER_CURSOR_POS_FILE", unix_path,
                                      sizeof(unix_path));
  if (len == 0 || len >= sizeof(unix_path)) {
    return FALSE;
  }
  int n = wsprintfA(out, "Z:%s", unix_path);
  return n > 0 && (DWORD)n < out_len;
}

static volatile LONGLONG g_forwarded_cursor;
static volatile LONG g_have_forwarded_cursor;

static void store_forwarded_cursor(INT32 x, INT32 y) {
  UINT64 packed = ((UINT64)(UINT32)x << 32) | (UINT32)y;
  InterlockedExchange64((LONGLONG volatile *)&g_forwarded_cursor,
                        (LONGLONG)packed);
  InterlockedExchange((LONG volatile *)&g_have_forwarded_cursor, 1);
}

static BOOL load_forwarded_cursor(LONG *x, LONG *y) {
  if (!InterlockedCompareExchange((LONG volatile *)&g_have_forwarded_cursor, 0,
                                  0)) {
    return FALSE;
  }
  UINT64 packed = (UINT64)InterlockedCompareExchange64(
      (LONGLONG volatile *)&g_forwarded_cursor, 0, 0);
  *x = (LONG)(INT32)(packed >> 32);
  *y = (LONG)(INT32)(packed & 0xFFFFFFFF);
  return TRUE;
}

typedef BOOL(WINAPI *GetCursorPos_t)(LPPOINT);
static GetCursorPos_t real_GetCursorPos;

static BOOL WINAPI fake_GetCursorPos(LPPOINT lpPoint) {
  if (!lpPoint) {
    return real_GetCursorPos ? real_GetCursorPos(lpPoint) : FALSE;
  }

  LONG x, y;
  if (load_forwarded_cursor(&x, &y)) {
    lpPoint->x = x;
    lpPoint->y = y;
    return TRUE;
  }

  return real_GetCursorPos ? real_GetCursorPos(lpPoint) : FALSE;
}

static snare_inline_t g_get_cursor_pos_hook;

static void install_get_cursor_pos_hook(void) {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (!user32) {
    user32 = LoadLibraryW(L"user32.dll");
  }
  if (!user32) {
    debug_log("install_get_cursor_pos_hook: could not resolve user32.dll");
    return;
  }

  void *target = (void *)GetProcAddress(user32, "GetCursorPos");
  if (!target) {
    debug_log(
        "install_get_cursor_pos_hook: GetProcAddress(GetCursorPos) failed");
    return;
  }

  snare_inline_t hook = snare_inline_new(target, (void *)fake_GetCursorPos);
  if (!hook) {
    debug_log("install_get_cursor_pos_hook: snare_inline_new failed");
    return;
  }

  if (snare_inline_install(hook) != 0) {
    debug_log("install_get_cursor_pos_hook: snare_inline_install failed");
    snare_inline_free(hook);
    return;
  }

  real_GetCursorPos = (GetCursorPos_t)snare_inline_get_trampoline(hook);
  g_get_cursor_pos_hook = hook;
  debug_log("install_get_cursor_pos_hook: inline hook installed on "
            "user32.dll!GetCursorPos");
}

/*
 * Wallpaper Engine polls GetCursorPos() per monitor and converts it with
 * ScreenToClient(wallpaper_hwnd, &pt) without checking whether the point lies
 * inside that wallpaper window. For side-by-side monitors, a cursor on monitor
 * A has an out-of-bounds X but an in-bounds Y on monitor B, so shaders/effects
 * that clamp X to [0, 1] animate vertically along monitor B's edge whenever the
 * cursor moves on monitor A.
 *
 * Returning FALSE when the cursor falls outside a wallpaper child window's
 * client rect makes Wallpaper Engine skip updating that monitor's pointer.
 */
typedef BOOL(WINAPI *ScreenToClient_t)(HWND, LPPOINT);
static ScreenToClient_t real_ScreenToClient;

static BOOL is_wallpaper_child_window(HWND hwnd) {
  if (!hwnd || !g_fake_empty_workerw || hwnd == g_fake_empty_workerw) {
    return FALSE;
  }
  HWND cur = GetParent(hwnd);
  for (int depth = 0; cur && depth < 32; depth++) {
    if (cur == g_fake_empty_workerw) {
      return TRUE;
    }
    cur = GetParent(cur);
  }
  return FALSE;
}

static BOOL WINAPI fake_ScreenToClient(HWND hwnd, LPPOINT lpPoint) {
  if (!real_ScreenToClient) {
    return FALSE;
  }
  if (!lpPoint || !is_wallpaper_child_window(hwnd)) {
    return real_ScreenToClient(hwnd, lpPoint);
  }

  POINT pt = *lpPoint;
  if (!real_ScreenToClient(hwnd, &pt)) {
    return FALSE;
  }

  RECT rc;
  if (GetClientRect && GetClientRect(hwnd, &rc) && rc.right > rc.left &&
      rc.bottom > rc.top) {
    if (pt.x < rc.left || pt.x >= rc.right || pt.y < rc.top ||
        pt.y >= rc.bottom) {
      return FALSE;
    }
  }

  *lpPoint = pt;
  return TRUE;
}

static void install_screen_to_client_hook(void) {
  /* Pre-seed with the resolved user32!ScreenToClient before patching IATs so
   * concurrent callers cannot observe a NULL real_ScreenToClient. */
  real_ScreenToClient = ScreenToClient;
  FARPROC orig = NULL;
  int patched =
      patch_iat_all_modules("USER32.dll", "ScreenToClient",
                            (FARPROC)(void *)fake_ScreenToClient, &orig);
  if (orig) {
    real_ScreenToClient = (ScreenToClient_t)(void *)orig;
  }
  {
    char logbuf[96];
    wsprintfA(logbuf,
              "install_screen_to_client_hook: patch_iat_all_modules "
              "ScreenToClient patched=%d modules",
              patched);
    debug_log(logbuf);
  }
}

#define WP_CURSOR_IPC_MAGIC 0x57504332u
#define WP_CURSOR_NORM_SCALE 1000000LL
#define WP_CURSOR_POLL_MS 8
#define WP_MONITOR_REFRESH_POLLS 128
#define WP_MAX_WIN_MONITORS 16
#define WP_MONITOR_SIZE_TOLERANCE 2

typedef struct {
  UINT32 magic;
  INT32 x;
  INT32 y;
  UINT32 has_monitor;
  INT32 u_fp;
  INT32 v_fp;
  INT32 scx_fp;
  INT32 scy_fp;
  INT32 phys_w;
  INT32 phys_h;
} wp_cursor_ipc_t;

typedef struct {
  RECT rc;
  BOOL is_primary;
} wp_win_monitor_t;

typedef struct {
  wp_win_monitor_t items[WP_MAX_WIN_MONITORS];
  int count;
} wp_win_monitor_list_t;

static BOOL CALLBACK enum_monitor_cb(HMONITOR hmon, HDC hdc, LPRECT lprect,
                                     LPARAM lparam) {
  (void)hdc;
  wp_win_monitor_list_t *list = (wp_win_monitor_list_t *)(ULONG_PTR)lparam;
  if (!list || list->count >= WP_MAX_WIN_MONITORS) {
    return FALSE;
  }

  MONITORINFO mi;
  mi.cbSize = sizeof(mi);
  wp_win_monitor_t mon;
  if (GetMonitorInfoW && GetMonitorInfoW(hmon, &mi)) {
    mon.rc = mi.rcMonitor;
    mon.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  } else if (lprect) {
    mon.rc = *lprect;
    mon.is_primary = FALSE;
  } else {
    return TRUE;
  }

  if (mon.rc.right > mon.rc.left && mon.rc.bottom > mon.rc.top) {
    list->items[list->count++] = mon;
  }
  return TRUE;
}

static BOOL monitor_lists_equal(const wp_win_monitor_list_t *a,
                                const wp_win_monitor_list_t *b) {
  if (a->count != b->count) {
    return FALSE;
  }
  for (int i = 0; i < a->count; i++) {
    if (a->items[i].rc.left != b->items[i].rc.left ||
        a->items[i].rc.top != b->items[i].rc.top ||
        a->items[i].rc.right != b->items[i].rc.right ||
        a->items[i].rc.bottom != b->items[i].rc.bottom ||
        a->items[i].is_primary != b->items[i].is_primary) {
      return FALSE;
    }
  }
  return TRUE;
}

static void refresh_win_monitors(wp_win_monitor_list_t *cached) {
  if (!EnumDisplayMonitors) {
    return;
  }
  wp_win_monitor_list_t fresh;
  fresh.count = 0;
  if (!EnumDisplayMonitors(NULL, NULL, enum_monitor_cb,
                           (LPARAM)(ULONG_PTR)&fresh) ||
      fresh.count == 0) {
    return;
  }
  if (!monitor_lists_equal(cached, &fresh)) {
    *cached = fresh;
    for (int i = 0; i < cached->count; i++) {
      const RECT *r = &cached->items[i].rc;
      char logbuf[128];
      wsprintfA(logbuf,
                "cursor monitor[%d]: (%ld,%ld)-(%ld,%ld) %ldx%ld primary=%d", i,
                (long)r->left, (long)r->top, (long)r->right, (long)r->bottom,
                (long)(r->right - r->left), (long)(r->bottom - r->top),
                cached->items[i].is_primary ? 1 : 0);
      debug_log(logbuf);
    }
  }
}

static INT64 abs_i64(INT64 v) { return v < 0 ? -v : v; }

static BOOL map_monitor_cursor(const wp_win_monitor_list_t *mons,
                               const wp_cursor_ipc_t *ipc, INT32 *out_x,
                               INT32 *out_y) {
  if (!mons || mons->count <= 0) {
    return FALSE;
  }

  int best_idx = 0;
  if (mons->count > 1) {
    INT64 min_x = mons->items[0].rc.left;
    INT64 min_y = mons->items[0].rc.top;
    INT64 max_x = mons->items[0].rc.right;
    INT64 max_y = mons->items[0].rc.bottom;
    for (int i = 1; i < mons->count; i++) {
      const RECT *r = &mons->items[i].rc;
      if (r->left < min_x)
        min_x = r->left;
      if (r->top < min_y)
        min_y = r->top;
      if (r->right > max_x)
        max_x = r->right;
      if (r->bottom > max_y)
        max_y = r->bottom;
    }

    INT64 bw = max_x - min_x;
    INT64 bh = max_y - min_y;

    BOOL have_size_match = FALSE;
    if (ipc->phys_w > 0 && ipc->phys_h > 0) {
      for (int i = 0; i < mons->count; i++) {
        INT64 w = (INT64)mons->items[i].rc.right - mons->items[i].rc.left;
        INT64 h = (INT64)mons->items[i].rc.bottom - mons->items[i].rc.top;
        if (abs_i64(w - ipc->phys_w) <= WP_MONITOR_SIZE_TOLERANCE &&
            abs_i64(h - ipc->phys_h) <= WP_MONITOR_SIZE_TOLERANCE) {
          have_size_match = TRUE;
          break;
        }
      }
    }

    INT64 best_dist2 = -1;
    for (int i = 0; i < mons->count; i++) {
      const RECT *r = &mons->items[i].rc;
      INT64 w = (INT64)r->right - r->left;
      INT64 h = (INT64)r->bottom - r->top;
      if (have_size_match &&
          (abs_i64(w - ipc->phys_w) > WP_MONITOR_SIZE_TOLERANCE ||
           abs_i64(h - ipc->phys_h) > WP_MONITOR_SIZE_TOLERANCE)) {
        continue;
      }

      INT64 cx2 = (r->left - min_x) * 2 + w;
      INT64 cy2 = (r->top - min_y) * 2 + h;
      INT64 wcx = bw > 0 ? (cx2 * WP_CURSOR_NORM_SCALE) / (bw * 2)
                         : (WP_CURSOR_NORM_SCALE / 2);
      INT64 wcy = bh > 0 ? (cy2 * WP_CURSOR_NORM_SCALE) / (bh * 2)
                         : (WP_CURSOR_NORM_SCALE / 2);
      INT64 dx = wcx - (INT64)ipc->scx_fp;
      INT64 dy = wcy - (INT64)ipc->scy_fp;
      INT64 dist2 = dx * dx + dy * dy;
      if (best_dist2 < 0 || dist2 < best_dist2) {
        best_dist2 = dist2;
        best_idx = i;
      }
    }
  }

  const RECT *rc = &mons->items[best_idx].rc;
  INT64 u = ipc->u_fp;
  INT64 v = ipc->v_fp;
  if (u < 0)
    u = 0;
  if (u > WP_CURSOR_NORM_SCALE)
    u = WP_CURSOR_NORM_SCALE;
  if (v < 0)
    v = 0;
  if (v > WP_CURSOR_NORM_SCALE)
    v = WP_CURSOR_NORM_SCALE;

  INT64 w = (INT64)rc->right - rc->left;
  INT64 h = (INT64)rc->bottom - rc->top;
  *out_x = (INT32)(rc->left +
                   (u * w + WP_CURSOR_NORM_SCALE / 2) / WP_CURSOR_NORM_SCALE);
  *out_y = (INT32)(rc->top +
                   (v * h + WP_CURSOR_NORM_SCALE / 2) / WP_CURSOR_NORM_SCALE);
  return TRUE;
}

static DWORD WINAPI cursor_ipc_poll_thread(LPVOID param) {
  (void)param;

  char path[MAX_PATH + 2];
  if (!get_cursor_pos_file_path(path, sizeof(path))) {
    debug_log("cursor_ipc_poll_thread: WALLPIPER_CURSOR_POS_FILE not set");
    return 0;
  }

  debug_log("cursor_ipc_poll_thread: started");

  wp_win_monitor_list_t monitors;
  monitors.count = 0;
  unsigned int poll_count = 0;

  for (;;) {
    Sleep(WP_CURSOR_POLL_MS);

    HANDLE h =
        CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      continue;
    }

    union {
      wp_cursor_ipc_t v2;
      INT32 legacy[2];
    } payload;
    DWORD read_bytes = 0;
    BOOL ok = ReadFile(h, &payload, sizeof(payload), &read_bytes, NULL);
    CloseHandle(h);

    if (!ok) {
      continue;
    }

    INT32 win_x = 0;
    INT32 win_y = 0;
    if (read_bytes == sizeof(wp_cursor_ipc_t) &&
        payload.v2.magic == WP_CURSOR_IPC_MAGIC) {
      if (payload.v2.has_monitor) {
        if (monitors.count == 0 ||
            (poll_count % WP_MONITOR_REFRESH_POLLS) == 0) {
          refresh_win_monitors(&monitors);
        }
        poll_count++;
        if (!map_monitor_cursor(&monitors, &payload.v2, &win_x, &win_y)) {
          win_x = payload.v2.x;
          win_y = payload.v2.y;
        }
      } else {
        win_x = payload.v2.x;
        win_y = payload.v2.y;
      }
      store_forwarded_cursor(win_x, win_y);
    } else if (read_bytes == sizeof(payload.legacy)) {
      store_forwarded_cursor(payload.legacy[0], payload.legacy[1]);
    }
  }

  return 0;
}

void install_cursor_hooks(void) {
  install_get_cursor_pos_hook();
  install_screen_to_client_hook();

  HANDLE cursor_thread =
      CreateThread(NULL, 0, cursor_forward_thread, NULL, 0, NULL);
  if (cursor_thread) {
    CloseHandle(cursor_thread);
  }

  HANDLE cursor_ipc_thread =
      CreateThread(NULL, 0, cursor_ipc_poll_thread, NULL, 0, NULL);
  if (cursor_ipc_thread) {
    CloseHandle(cursor_ipc_thread);
  }
}
