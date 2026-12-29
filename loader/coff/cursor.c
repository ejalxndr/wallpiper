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

/* must keep up with the portal's ~8ms cursor sampling for smooth web input */
#define CURSOR_IPC_POLL_MS 8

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
static volatile LONG g_forwarded_left_down;
static volatile LONG g_forwarded_left_latch_until;

/* Hold quick clicks long enough for a 25 FPS scene loop polling GetKeyState */
#define FORWARDED_CLICK_LATCH_MS 45

static BOOL is_forwarded_left_pressed(void) {
  if (InterlockedCompareExchange(&g_forwarded_left_down, 0, 0) != 0) {
    return TRUE;
  }
  DWORD until =
      (DWORD)InterlockedCompareExchange(&g_forwarded_left_latch_until, 0, 0);
  if (until != 0 && (INT32)(until - GetTickCount()) > 0) {
    return TRUE;
  }
  return FALSE;
}

typedef SHORT(WINAPI *GetKeyState_t)(int);
static GetKeyState_t real_GetKeyState;

static SHORT WINAPI fake_GetKeyState(int nVirtKey) {
  if (nVirtKey == VK_LBUTTON && is_forwarded_left_pressed()) {
    return (SHORT)0x8000;
  }
  return real_GetKeyState ? real_GetKeyState(nVirtKey) : 0;
}

/*
 * Web wallpapers: webwallpaper64.exe hosts a *windowed* CEF browser under our
 * hidden WorkerW and never receives real mouse input, and WE's own forwarding
 * (which polls the real cursor inside webwallpaper64.exe) doesn't reach the
 * page under Wine. Chromium does accept WM_MOUSEMOVE / WM_LBUTTONDOWN /
 * WM_LBUTTONUP posted to its Chrome_RenderWidgetHostHWND, so post the
 * forwarded cursor and desktop clicks there directly.
 * Only touched from cursor_ipc_poll_thread.
 */
#define WEB_TARGET_MAX 8
#define WEB_TARGET_REFRESH_MS 500

static HWND g_web_targets[WEB_TARGET_MAX];
static int g_web_target_count;
static DWORD g_web_targets_refreshed_at;
static BOOL g_web_targets_valid;
static HWND g_pressed_web_target;

static INT_PTR CALLBACK collect_web_target(HWND hwnd, LPARAM lparam) {
  (void)lparam;
  char cls[64];
  if (g_web_target_count < WEB_TARGET_MAX &&
      GetClassNameA(hwnd, cls, sizeof(cls)) > 0 &&
      names_equal(cls, "Chrome_RenderWidgetHostHWND")) {
    g_web_targets[g_web_target_count++] = hwnd;
  }
  return TRUE;
}

static void refresh_web_targets(void) {
  DWORD now = GetTickCount();
  if (g_web_targets_valid &&
      now - g_web_targets_refreshed_at < WEB_TARGET_REFRESH_MS) {
    return;
  }
  g_web_target_count = 0;
  if (g_fake_empty_workerw) {
    EnumChildWindows(g_fake_empty_workerw, collect_web_target, 0);
  }
  g_web_targets_refreshed_at = now;
  g_web_targets_valid = TRUE;
}

static void forward_cursor_to_web_wallpapers(LONG x, LONG y, UINT32 buttons,
                                             BOOL moved, BOOL pressed,
                                             BOOL released) {
  refresh_web_targets();
  WPARAM move_wparam = (buttons & 1u) ? MK_LBUTTON : 0;
  HWND hit_target = NULL;
  POINT hit_pt = {0, 0};

  for (int i = 0; i < g_web_target_count; i++) {
    HWND target = g_web_targets[i];
    POINT pt = {x, y};
    RECT rc;
    if (!ScreenToClient(target, &pt) || !GetClientRect(target, &rc)) {
      g_web_targets_valid = FALSE; /* window went away, rescan next time */
      if (target == g_pressed_web_target) {
        g_pressed_web_target = NULL;
      }
      continue;
    }
    if (pt.x < rc.left || pt.y < rc.top || pt.x >= rc.right ||
        pt.y >= rc.bottom) {
      continue;
    }
    hit_target = target;
    hit_pt = pt;
    break;
  }

  if (hit_target) {
    if (moved || pressed) {
      PostMessageW(hit_target, WM_MOUSEMOVE, move_wparam,
                   MAKELPARAM(hit_pt.x, hit_pt.y));
    }
    if (pressed) {
      PostMessageW(hit_target, WM_LBUTTONDOWN, MK_LBUTTON,
                   MAKELPARAM(hit_pt.x, hit_pt.y));
      g_pressed_web_target = hit_target;
    }
  }

  if (released) {
    HWND up_target = g_pressed_web_target ? g_pressed_web_target : hit_target;
    g_pressed_web_target = NULL;
    if (up_target) {
      POINT pt = {x, y};
      if (ScreenToClient(up_target, &pt)) {
        PostMessageW(up_target, WM_LBUTTONUP, 0, MAKELPARAM(pt.x, pt.y));
      }
    }
  }
}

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

static DWORD WINAPI cursor_ipc_poll_thread(LPVOID param) {
  (void)param;

  char path[MAX_PATH + 2];
  if (!get_cursor_pos_file_path(path, sizeof(path))) {
    debug_log("cursor_ipc_poll_thread: WALLPIPER_CURSOR_POS_FILE not set");
    return 0;
  }

  debug_log("cursor_ipc_poll_thread: started");

  INT32 last_x = 0, last_y = 0;
  UINT32 last_press_seq = 0, last_release_seq = 0;
  BOOL have_last = FALSE;

  for (;;) {
    Sleep(CURSOR_IPC_POLL_MS);

    HANDLE h =
        CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      continue;
    }

    INT32 payload[5];
    DWORD read_bytes = 0;
    BOOL ok = ReadFile(h, payload, sizeof(payload), &read_bytes, NULL);
    CloseHandle(h);

    if (!ok || read_bytes < (DWORD)(2 * sizeof(INT32))) {
      continue;
    }

    INT32 x = payload[0];
    INT32 y = payload[1];
    UINT32 buttons = 0;
    UINT32 press_seq = 0;
    UINT32 release_seq = 0;
    if (read_bytes >= (DWORD)(5 * sizeof(INT32))) {
      buttons = (UINT32)payload[2];
      press_seq = (UINT32)payload[3];
      release_seq = (UINT32)payload[4];
    }

    store_forwarded_cursor(x, y);
    InterlockedExchange(&g_forwarded_left_down, (buttons & 1u) ? 1 : 0);

    BOOL moved = !have_last || x != last_x || y != last_y;
    BOOL pressed = have_last && press_seq != last_press_seq;
    BOOL released = have_last && release_seq != last_release_seq;
    if (pressed) {
      DWORD until = GetTickCount() + FORWARDED_CLICK_LATCH_MS;
      if (until == 0) {
        until = 1;
      }
      InterlockedExchange(&g_forwarded_left_latch_until, (LONG)until);
    }

    if (moved || pressed || released) {
      forward_cursor_to_web_wallpapers(x, y, buttons, moved, pressed, released);
    }

    last_x = x;
    last_y = y;
    last_press_seq = press_seq;
    last_release_seq = release_seq;
    have_last = TRUE;
  }

  return 0;
}

void install_cursor_hooks(void) {
  install_get_cursor_pos_hook();

  FARPROC orig_gks =
      patch_iat(GetModuleHandleW(NULL), "USER32.dll", "GetKeyState",
                (FARPROC)(void *)fake_GetKeyState);
  real_GetKeyState = (GetKeyState_t)(void *)orig_gks;
  debug_log(orig_gks ? "install_cursor_hooks: patch_iat GetKeyState OK"
                     : "install_cursor_hooks: patch_iat GetKeyState NOT FOUND");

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
