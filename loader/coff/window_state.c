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

#include "window_state.h"
#include "pe_iat.h"
#include "util.h"

/*
 * Expose native Linux focused, maximized, and fullscreen windows to Wallpaper
 * Engine's built-in pause/stop detector via synthetic Win32 proxy HWNDs.
 *
 * Wallpaper Engine polls GetForegroundWindow(), EnumWindows(),
 * GetWindowLongW(), GetWindowRect(), IsIconic(), IsWindowVisible(),
 * MonitorFromWindow(), GetWindowThreadProcessId(), and
 * DwmGetWindowAttribute(DWMWA_CLOAKED) to apply all playback* rules
 * (per-monitor or all-monitor pause, stop, mute, VRAM unload, and automatic
 * reload). Answering those queries with per-monitor proxy HWNDs derived from
 * the portal's WINDOW_STATE snapshot lets Wallpaper Engine's own state machine
 * drive every rule without fighting manual tray pause/mute or spawning helper
 * processes.
 */

#define WP_WINDOW_STATE_IPC_MAGIC 0x57505753u
#define WP_WINDOW_STATE_MAX_MONITORS 16
#define WP_WINDOW_STATE_FOCUSED 1u
#define WP_WINDOW_STATE_MAXIMIZED 2u
#define WP_WINDOW_STATE_FULLSCREEN 4u

#define WP_WINDOW_STATE_REFRESH_MS 100
#define WP_MONITOR_REFRESH_MS 2000
#define WP_MONITOR_SIZE_TOLERANCE 2

#define WP_PROXY_BASE 0x7F570000ULL
#define WP_PROXY_KIND_MASK 0x0000FF00ULL
#define WP_PROXY_INDEX_MASK 0x000000FFULL
#define WP_PROXY_FULLSCREEN 0x00000100ULL
#define WP_PROXY_MAXIMIZED 0x00000200ULL
#define WP_PROXY_FOCUSED 0x00000300ULL

#define WP_PROXY_FAKE_PID 0x7FFF0001u
#define WP_PROXY_CLASS_NAME L"WallpiperHostWindow"

typedef struct {
  INT32 x;
  INT32 y;
  INT32 phys_w;
  INT32 phys_h;
  UINT32 is_primary;
  UINT32 flags;
} wp_window_state_monitor_ipc_t;

typedef struct {
  UINT32 magic;
  UINT32 count;
  wp_window_state_monitor_ipc_t monitors[WP_WINDOW_STATE_MAX_MONITORS];
} wp_window_state_ipc_t;

typedef struct {
  HMONITOR hmon;
  RECT rc;
  BOOL is_primary;
} wp_win_mon_entry_t;

typedef struct {
  BOOL valid;
  char ipc_path[MAX_PATH + 2];
  BOOL have_ipc_path;
  DWORD last_ipc_refresh;
  DWORD last_mon_refresh;
  wp_win_mon_entry_t win_mons[WP_WINDOW_STATE_MAX_MONITORS];
  UINT32 win_flags[WP_WINDOW_STATE_MAX_MONITORS];
  int win_count;
  HWND fg_hwnd;
  HWND enum_proxies[WP_WINDOW_STATE_MAX_MONITORS + 1];
  int enum_proxy_count;
} wp_window_state_t;

static wp_window_state_t g_ws;
static volatile LONG g_ws_lock;

static void ws_lock(void) {
  while (InterlockedCompareExchange(&g_ws_lock, 1, 0) != 0) {
    Sleep(0);
  }
}

static void ws_unlock(void) { InterlockedExchange(&g_ws_lock, 0); }

static HWND make_proxy_hwnd(UINT64 kind, int mon_index) {
  return (HWND)(ULONG_PTR)(WP_PROXY_BASE | kind | ((UINT64)(mon_index & 0xFF)));
}

static BOOL decode_proxy_hwnd(HWND hwnd, UINT64 *out_kind, int *out_index) {
  UINT64 val = (UINT64)(ULONG_PTR)hwnd;
  if ((val & ~0xFFFFULL) != WP_PROXY_BASE) {
    return FALSE;
  }
  UINT64 kind = val & WP_PROXY_KIND_MASK;
  if (kind != WP_PROXY_FULLSCREEN && kind != WP_PROXY_MAXIMIZED &&
      kind != WP_PROXY_FOCUSED) {
    return FALSE;
  }
  int idx = (int)(val & WP_PROXY_INDEX_MASK);
  if (idx < 0 || idx >= WP_WINDOW_STATE_MAX_MONITORS) {
    return FALSE;
  }
  if (out_kind) {
    *out_kind = kind;
  }
  if (out_index) {
    *out_index = idx;
  }
  return TRUE;
}

BOOL window_state_is_proxy_hwnd(HWND hwnd) {
  return decode_proxy_hwnd(hwnd, NULL, NULL);
}

static void compute_proxy_rect(const RECT *mon_rc, UINT64 kind, LPRECT out_rc) {
  if (kind == WP_PROXY_FULLSCREEN) {
    *out_rc = *mon_rc;
    return;
  }

  LONG w = mon_rc->right - mon_rc->left;
  LONG h = mon_rc->bottom - mon_rc->top;
  LONG dx = w > 120 ? 40 : (w > 4 ? w / 4 : 0);
  LONG dy = h > 120 ? 40 : (h > 4 ? h / 4 : 0);
  out_rc->left = mon_rc->left + dx;
  out_rc->top = mon_rc->top + dy;
  out_rc->right = mon_rc->right - dx;
  out_rc->bottom = mon_rc->bottom - dy;
}

BOOL window_state_get_proxy_rect(HWND hwnd, LPRECT out_rc) {
  UINT64 kind = 0;
  int idx = 0;
  if (!out_rc || !decode_proxy_hwnd(hwnd, &kind, &idx)) {
    return FALSE;
  }

  ws_lock();
  if (idx >= g_ws.win_count) {
    ws_unlock();
    return FALSE;
  }
  RECT mon_rc = g_ws.win_mons[idx].rc;
  ws_unlock();

  compute_proxy_rect(&mon_rc, kind, out_rc);
  return TRUE;
}

typedef struct {
  wp_win_mon_entry_t items[WP_WINDOW_STATE_MAX_MONITORS];
  int count;
} ws_mon_enum_t;

static BOOL CALLBACK ws_enum_monitor_cb(HMONITOR hmon, HDC hdc, LPRECT lprect,
                                        LPARAM lparam) {
  (void)hdc;
  ws_mon_enum_t *list = (ws_mon_enum_t *)(ULONG_PTR)lparam;
  if (!list || list->count >= WP_WINDOW_STATE_MAX_MONITORS) {
    return FALSE;
  }

  MONITORINFO mi;
  mi.cbSize = sizeof(mi);
  wp_win_mon_entry_t entry;
  entry.hmon = hmon;
  if (GetMonitorInfoW && GetMonitorInfoW(hmon, &mi)) {
    entry.rc = mi.rcMonitor;
    entry.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  } else if (lprect) {
    entry.rc = *lprect;
    entry.is_primary = FALSE;
  } else {
    return TRUE;
  }

  if (entry.rc.right > entry.rc.left && entry.rc.bottom > entry.rc.top) {
    list->items[list->count++] = entry;
  }
  return TRUE;
}

static INT64 ws_abs_i64(INT64 v) { return v < 0 ? -v : v; }

static void compute_spatial_ranks(const INT32 *xs, const INT32 *ys, int count,
                                  int *ranks_out) {
  for (int i = 0; i < count; i++) {
    int rank = 0;
    for (int j = 0; j < count; j++) {
      if (j == i) {
        continue;
      }
      if (xs[j] < xs[i] || (xs[j] == xs[i] && ys[j] < ys[i]) ||
          (xs[j] == xs[i] && ys[j] == ys[i] && j < i)) {
        rank++;
      }
    }
    ranks_out[i] = rank;
  }
}

static void map_portal_monitors_locked(const wp_window_state_ipc_t *ipc) {
  for (int w = 0; w < g_ws.win_count; w++) {
    g_ws.win_flags[w] = 0;
  }

  int pcount = (int)ipc->count;
  if (pcount > WP_WINDOW_STATE_MAX_MONITORS) {
    pcount = WP_WINDOW_STATE_MAX_MONITORS;
  }
  if (pcount <= 0 || g_ws.win_count <= 0) {
    return;
  }

  INT32 p_xs[WP_WINDOW_STATE_MAX_MONITORS];
  INT32 p_ys[WP_WINDOW_STATE_MAX_MONITORS];
  int p_ranks[WP_WINDOW_STATE_MAX_MONITORS];
  for (int p = 0; p < pcount; p++) {
    p_xs[p] = ipc->monitors[p].x;
    p_ys[p] = ipc->monitors[p].y;
  }
  compute_spatial_ranks(p_xs, p_ys, pcount, p_ranks);

  INT32 w_xs[WP_WINDOW_STATE_MAX_MONITORS];
  INT32 w_ys[WP_WINDOW_STATE_MAX_MONITORS];
  int w_ranks[WP_WINDOW_STATE_MAX_MONITORS];
  for (int w = 0; w < g_ws.win_count; w++) {
    w_xs[w] = (INT32)g_ws.win_mons[w].rc.left;
    w_ys[w] = (INT32)g_ws.win_mons[w].rc.top;
  }
  compute_spatial_ranks(w_xs, w_ys, g_ws.win_count, w_ranks);

  BOOL p_used[WP_WINDOW_STATE_MAX_MONITORS];
  BOOL w_used[WP_WINDOW_STATE_MAX_MONITORS];
  for (int i = 0; i < WP_WINDOW_STATE_MAX_MONITORS; i++) {
    p_used[i] = FALSE;
    w_used[i] = FALSE;
  }

  /* Pass 1: physical resolution match, breaking ties by spatial rank
   * (and primary flag only when rank distance ties). Wayland does not
   * standardize primary outputs across clients, so Wine's MONITORINFOF_PRIMARY
   * can disagree with the compositor's primary screen. */
  for (int p = 0; p < pcount; p++) {
    INT32 pw = ipc->monitors[p].phys_w;
    INT32 ph = ipc->monitors[p].phys_h;
    if (pw <= 0 || ph <= 0) {
      continue;
    }
    int best_w = -1;
    int best_diff = 0x7FFFFFFF;
    BOOL best_primary_match = FALSE;
    for (int w = 0; w < g_ws.win_count; w++) {
      if (w_used[w]) {
        continue;
      }
      INT64 ww = (INT64)g_ws.win_mons[w].rc.right - g_ws.win_mons[w].rc.left;
      INT64 wh = (INT64)g_ws.win_mons[w].rc.bottom - g_ws.win_mons[w].rc.top;
      if (ws_abs_i64(ww - pw) <= WP_MONITOR_SIZE_TOLERANCE &&
          ws_abs_i64(wh - ph) <= WP_MONITOR_SIZE_TOLERANCE) {
        int diff = p_ranks[p] - w_ranks[w];
        if (diff < 0) {
          diff = -diff;
        }
        BOOL primary_match =
            ((ipc->monitors[p].is_primary != 0) == g_ws.win_mons[w].is_primary);
        if (diff < best_diff ||
            (diff == best_diff && primary_match && !best_primary_match)) {
          best_diff = diff;
          best_primary_match = primary_match;
          best_w = w;
        }
      }
    }
    if (best_w >= 0) {
      g_ws.win_flags[best_w] = ipc->monitors[p].flags;
      p_used[p] = TRUE;
      w_used[best_w] = TRUE;
    }
  }

  /* Pass 2: remaining unmatched monitors by closest spatial rank */
  for (int p = 0; p < pcount; p++) {
    if (p_used[p]) {
      continue;
    }
    int best_w = -1;
    int best_diff = 0x7FFFFFFF;
    BOOL best_primary_match = FALSE;
    for (int w = 0; w < g_ws.win_count; w++) {
      if (w_used[w]) {
        continue;
      }
      int diff = p_ranks[p] - w_ranks[w];
      if (diff < 0) {
        diff = -diff;
      }
      BOOL primary_match =
          ((ipc->monitors[p].is_primary != 0) == g_ws.win_mons[w].is_primary);
      if (diff < best_diff ||
          (diff == best_diff && primary_match && !best_primary_match)) {
        best_diff = diff;
        best_primary_match = primary_match;
        best_w = w;
      }
    }
    if (best_w >= 0) {
      g_ws.win_flags[best_w] = ipc->monitors[p].flags;
      p_used[p] = TRUE;
      w_used[best_w] = TRUE;
    }
  }
}

static void rebuild_proxies_locked(void) {
  g_ws.fg_hwnd = NULL;
  g_ws.enum_proxy_count = 0;

  int fg_mon = -1;
  UINT64 fg_kind = 0;

  for (int w = 0; w < g_ws.win_count; w++) {
    if (g_ws.win_flags[w] & WP_WINDOW_STATE_FOCUSED) {
      fg_mon = w;
      if (g_ws.win_flags[w] & WP_WINDOW_STATE_FULLSCREEN) {
        fg_kind = WP_PROXY_FULLSCREEN;
      } else if (g_ws.win_flags[w] & WP_WINDOW_STATE_MAXIMIZED) {
        fg_kind = WP_PROXY_MAXIMIZED;
      } else {
        fg_kind = WP_PROXY_FOCUSED;
      }
      break;
    }
  }

  if (fg_mon < 0) {
    for (int w = 0; w < g_ws.win_count; w++) {
      if (g_ws.win_flags[w] & WP_WINDOW_STATE_FULLSCREEN) {
        fg_mon = w;
        fg_kind = WP_PROXY_FULLSCREEN;
        break;
      }
    }
  }

  if (fg_mon >= 0) {
    g_ws.fg_hwnd = make_proxy_hwnd(fg_kind, fg_mon);
    g_ws.enum_proxies[g_ws.enum_proxy_count++] = g_ws.fg_hwnd;
  }

  for (int w = 0; w < g_ws.win_count; w++) {
    if (!(g_ws.win_flags[w] &
          (WP_WINDOW_STATE_MAXIMIZED | WP_WINDOW_STATE_FULLSCREEN))) {
      continue;
    }
    if (w == fg_mon &&
        (fg_kind == WP_PROXY_FULLSCREEN || fg_kind == WP_PROXY_MAXIMIZED)) {
      continue;
    }
    if (g_ws.enum_proxy_count < WP_WINDOW_STATE_MAX_MONITORS + 1) {
      g_ws.enum_proxies[g_ws.enum_proxy_count++] =
          make_proxy_hwnd(WP_PROXY_MAXIMIZED, w);
    }
  }
}

static void refresh_window_state(void) {
  ws_lock();
  if (!g_ws.have_ipc_path) {
    ws_unlock();
    return;
  }

  DWORD now = GetTickCount();
  if (g_ws.last_ipc_refresh != 0 &&
      now - g_ws.last_ipc_refresh < WP_WINDOW_STATE_REFRESH_MS) {
    ws_unlock();
    return;
  }
  g_ws.last_ipc_refresh = now ? now : 1;

  char path_copy[MAX_PATH + 2];
  for (int i = 0; i < MAX_PATH + 2; i++) {
    path_copy[i] = g_ws.ipc_path[i];
    if (path_copy[i] == '\0') {
      break;
    }
  }
  BOOL need_mons = (g_ws.win_count == 0 || g_ws.last_mon_refresh == 0 ||
                    now - g_ws.last_mon_refresh >= WP_MONITOR_REFRESH_MS);
  ws_unlock();

  /* Perform file I/O and EnumDisplayMonitors outside the spinlock. */
  HANDLE h =
      CreateFileA(path_copy, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    return;
  }

  wp_window_state_ipc_t ipc;
  DWORD read_bytes = 0;
  BOOL ok = ReadFile(h, &ipc, sizeof(ipc), &read_bytes, NULL);
  CloseHandle(h);

  if (!ok || read_bytes != sizeof(ipc) ||
      ipc.magic != WP_WINDOW_STATE_IPC_MAGIC ||
      ipc.count > WP_WINDOW_STATE_MAX_MONITORS) {
    return;
  }

  ws_mon_enum_t fresh_mons;
  fresh_mons.count = 0;
  if (need_mons && EnumDisplayMonitors) {
    EnumDisplayMonitors(NULL, NULL, ws_enum_monitor_cb,
                        (LPARAM)(ULONG_PTR)&fresh_mons);
  }

  ws_lock();
  if (fresh_mons.count > 0) {
    g_ws.win_count = fresh_mons.count;
    for (int i = 0; i < fresh_mons.count; i++) {
      g_ws.win_mons[i] = fresh_mons.items[i];
    }
    g_ws.last_mon_refresh = now ? now : 1;
  }
  if (g_ws.win_count > 0) {
    map_portal_monitors_locked(&ipc);
    rebuild_proxies_locked();
    g_ws.valid = TRUE;
  }
  ws_unlock();
}

typedef HWND(WINAPI *GetForegroundWindow_t)(VOID);
typedef BOOL(WINAPI *EnumWindows_t)(WNDENUMPROC, LPARAM);
typedef HWND(WINAPI *GetAncestor_t)(HWND, UINT);
typedef int(WINAPI *GetClassNameW_t)(HWND, LPWSTR, int);
typedef LONG(WINAPI *GetWindowLongW_t)(HWND, int);
typedef LONG_PTR(WINAPI *GetWindowLongPtrW_t)(HWND, int);
typedef BOOL(WINAPI *IsIconic_t)(HWND);
typedef BOOL(WINAPI *IsWindowVisible_t)(HWND);
typedef BOOL(WINAPI *IsWindow_t)(HWND);
typedef HMONITOR(WINAPI *MonitorFromWindow_t)(HWND, DWORD);
typedef BOOL(WINAPI *GetWindowRect_t)(HWND, LPRECT);
typedef DWORD(WINAPI *GetWindowThreadProcessId_t)(HWND, LPDWORD);

static GetForegroundWindow_t real_GetForegroundWindow;
static EnumWindows_t real_EnumWindows;
static GetAncestor_t real_GetAncestor;
static GetClassNameW_t real_GetClassNameW;
static GetWindowLongW_t real_GetWindowLongW;
static GetWindowLongPtrW_t real_GetWindowLongPtrW;
static IsIconic_t real_IsIconic;
static IsWindowVisible_t real_IsWindowVisible;
static IsWindow_t real_IsWindow;
static MonitorFromWindow_t real_MonitorFromWindow;
static GetWindowRect_t real_GetWindowRect;
static GetWindowThreadProcessId_t real_GetWindowThreadProcessId;

static HWND WINAPI fake_GetForegroundWindow(VOID) {
  refresh_window_state();

  ws_lock();
  BOOL valid = g_ws.valid;
  HWND fg = g_ws.fg_hwnd;
  ws_unlock();

  if (valid) {
    return fg;
  }
  return real_GetForegroundWindow ? real_GetForegroundWindow() : NULL;
}

static BOOL WINAPI fake_EnumWindows(WNDENUMPROC lpEnumFunc, LPARAM lParam) {
  if (real_EnumWindows && !real_EnumWindows(lpEnumFunc, lParam)) {
    return FALSE;
  }
  if (!lpEnumFunc) {
    return TRUE;
  }

  refresh_window_state();

  HWND proxies[WP_WINDOW_STATE_MAX_MONITORS + 1];
  int count = 0;

  ws_lock();
  if (g_ws.valid) {
    count = g_ws.enum_proxy_count;
    for (int i = 0; i < count; i++) {
      proxies[i] = g_ws.enum_proxies[i];
    }
  }
  ws_unlock();

  for (int i = 0; i < count; i++) {
    if (!lpEnumFunc(proxies[i], lParam)) {
      break;
    }
  }
  return TRUE;
}

static HWND WINAPI fake_GetAncestor(HWND hwnd, UINT gaFlags) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    return hwnd;
  }
  return real_GetAncestor ? real_GetAncestor(hwnd, gaFlags) : NULL;
}

static int WINAPI fake_GetClassNameW(HWND hwnd, LPWSTR lpClassName,
                                     int nMaxCount) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    if (!lpClassName || nMaxCount <= 0) {
      return 0;
    }
    const WCHAR *src = WP_PROXY_CLASS_NAME;
    int copied = 0;
    while (copied + 1 < nMaxCount && src[copied] != 0) {
      lpClassName[copied] = src[copied];
      copied++;
    }
    lpClassName[copied] = 0;
    return copied;
  }
  return real_GetClassNameW ? real_GetClassNameW(hwnd, lpClassName, nMaxCount)
                            : 0;
}

static DWORD proxy_window_style(UINT64 kind, int nIndex) {
  if (nIndex == GWL_STYLE) {
    if (kind == WP_PROXY_FULLSCREEN) {
      return WS_POPUP | WS_VISIBLE;
    }
    if (kind == WP_PROXY_MAXIMIZED) {
      return WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_MAXIMIZE;
    }
    return WS_OVERLAPPEDWINDOW | WS_VISIBLE;
  }
  if (nIndex == GWL_EXSTYLE) {
    return WS_EX_APPWINDOW;
  }
  return 0;
}

static LONG WINAPI fake_GetWindowLongW(HWND hwnd, int nIndex) {
  UINT64 kind = 0;
  if (decode_proxy_hwnd(hwnd, &kind, NULL)) {
    return (LONG)proxy_window_style(kind, nIndex);
  }
  return real_GetWindowLongW ? real_GetWindowLongW(hwnd, nIndex) : 0;
}

static LONG_PTR WINAPI fake_GetWindowLongPtrW(HWND hwnd, int nIndex) {
  UINT64 kind = 0;
  if (decode_proxy_hwnd(hwnd, &kind, NULL)) {
    return (LONG_PTR)(ULONG_PTR)proxy_window_style(kind, nIndex);
  }
  return real_GetWindowLongPtrW ? real_GetWindowLongPtrW(hwnd, nIndex) : 0;
}

static BOOL WINAPI fake_IsIconic(HWND hwnd) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    return FALSE;
  }
  return real_IsIconic ? real_IsIconic(hwnd) : FALSE;
}

static BOOL WINAPI fake_IsWindowVisible(HWND hwnd) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    return TRUE;
  }
  return real_IsWindowVisible ? real_IsWindowVisible(hwnd) : FALSE;
}

static BOOL WINAPI fake_IsWindow(HWND hwnd) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    return TRUE;
  }
  return real_IsWindow ? real_IsWindow(hwnd) : FALSE;
}

static HMONITOR WINAPI fake_MonitorFromWindow(HWND hwnd, DWORD dwFlags) {
  int idx = 0;
  if (decode_proxy_hwnd(hwnd, NULL, &idx)) {
    ws_lock();
    HMONITOR hmon = (idx < g_ws.win_count) ? g_ws.win_mons[idx].hmon : NULL;
    ws_unlock();
    return hmon;
  }
  return real_MonitorFromWindow ? real_MonitorFromWindow(hwnd, dwFlags) : NULL;
}

static BOOL WINAPI fake_GetWindowRect(HWND hwnd, LPRECT lpRect) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    return window_state_get_proxy_rect(hwnd, lpRect);
  }
  return real_GetWindowRect ? real_GetWindowRect(hwnd, lpRect) : FALSE;
}

static DWORD WINAPI fake_GetWindowThreadProcessId(HWND hwnd,
                                                  LPDWORD lpdwProcessId) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    if (lpdwProcessId) {
      *lpdwProcessId = WP_PROXY_FAKE_PID;
    }
    return WP_PROXY_FAKE_PID;
  }
  return real_GetWindowThreadProcessId
             ? real_GetWindowThreadProcessId(hwnd, lpdwProcessId)
             : 0;
}

static void patch_main_user32(const char *func_name, FARPROC replacement,
                              FARPROC *orig_out) {
  FARPROC orig =
      patch_iat(GetModuleHandleW(NULL), "USER32.dll", func_name, replacement);
  if (orig) {
    *orig_out = orig;
  }
}

void install_window_state_hooks(void) {
  char unix_path[MAX_PATH];
  DWORD len = GetEnvironmentVariableA("WALLPIPER_WINDOW_STATE_FILE", unix_path,
                                      sizeof(unix_path));
  if (len == 0 || len >= sizeof(unix_path)) {
    debug_log(
        "install_window_state_hooks: WALLPIPER_WINDOW_STATE_FILE not set");
    return;
  }

  int n = wsprintfA(g_ws.ipc_path, "Z:%s", unix_path);
  if (n <= 0 || (DWORD)n >= sizeof(g_ws.ipc_path)) {
    return;
  }
  g_ws.have_ipc_path = TRUE;

  /* Pre-seed real function pointers before patching IAT so concurrent callers
   * never observe a NULL trampoline. */
  real_GetForegroundWindow = GetForegroundWindow;
  real_EnumWindows = EnumWindows;
  real_GetAncestor = GetAncestor;
  real_GetClassNameW = GetClassNameW;
  real_GetWindowLongW = GetWindowLongW;
  real_GetWindowLongPtrW = GetWindowLongPtrW;
  real_IsIconic = IsIconic;
  real_IsWindowVisible = IsWindowVisible;
  real_IsWindow = IsWindow;
  real_MonitorFromWindow = MonitorFromWindow;
  real_GetWindowRect = GetWindowRect;
  real_GetWindowThreadProcessId = GetWindowThreadProcessId;

  patch_main_user32("GetForegroundWindow",
                    (FARPROC)(void *)fake_GetForegroundWindow,
                    (FARPROC *)&real_GetForegroundWindow);
  patch_main_user32("EnumWindows", (FARPROC)(void *)fake_EnumWindows,
                    (FARPROC *)&real_EnumWindows);
  patch_main_user32("GetAncestor", (FARPROC)(void *)fake_GetAncestor,
                    (FARPROC *)&real_GetAncestor);
  patch_main_user32("GetClassNameW", (FARPROC)(void *)fake_GetClassNameW,
                    (FARPROC *)&real_GetClassNameW);
  patch_main_user32("GetWindowLongW", (FARPROC)(void *)fake_GetWindowLongW,
                    (FARPROC *)&real_GetWindowLongW);
  patch_main_user32("GetWindowLongPtrW",
                    (FARPROC)(void *)fake_GetWindowLongPtrW,
                    (FARPROC *)&real_GetWindowLongPtrW);
  patch_main_user32("IsIconic", (FARPROC)(void *)fake_IsIconic,
                    (FARPROC *)&real_IsIconic);
  patch_main_user32("IsWindowVisible", (FARPROC)(void *)fake_IsWindowVisible,
                    (FARPROC *)&real_IsWindowVisible);
  patch_main_user32("IsWindow", (FARPROC)(void *)fake_IsWindow,
                    (FARPROC *)&real_IsWindow);
  patch_main_user32("MonitorFromWindow",
                    (FARPROC)(void *)fake_MonitorFromWindow,
                    (FARPROC *)&real_MonitorFromWindow);
  patch_main_user32("GetWindowRect", (FARPROC)(void *)fake_GetWindowRect,
                    (FARPROC *)&real_GetWindowRect);
  patch_main_user32("GetWindowThreadProcessId",
                    (FARPROC)(void *)fake_GetWindowThreadProcessId,
                    (FARPROC *)&real_GetWindowThreadProcessId);

  debug_log("install_window_state_hooks: installed");
}
