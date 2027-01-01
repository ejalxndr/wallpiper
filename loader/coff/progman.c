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

#include "progman.h"
#include "cursor.h"
#include "ipc_triggers.h"
#include "menu.h"
#include "native_window.h"
#include "pe_iat.h"
#include "spawn.h"
#include "taskbar_theme.h"
#include "tray.h"
#include "ui_shadow.h"
#include "util.h"
#include "video_audio.h"
#include "waitobj.h"
#include "wallpaper_tracker.h"
#include "window_visibility.h"

HWND g_fake_empty_workerw;
HWND g_fake_icon_workerw;
static HWND g_fake_progman;
static HWND g_fake_defview;
static volatile LONG g_progman_lock;
typedef HWND(WINAPI *FindWindowW_t)(LPCWSTR, LPCWSTR);
static FindWindowW_t real_FindWindowW;

/*
 * On real Windows, Progman and its WorkerW siblings belong to explorer.exe,
 * which runs its own independent message pump. If we created them on
 * wallpaper64.exe's main UI thread instead, any child thread (such as WE's
 * wallpaper transition thread) or child process (such as webwallpaper64.exe)
 * calling CreateWindowExW / ShowWindow / DestroyWindow on a WS_CHILD of
 * g_fake_empty_workerw sends synchronous cross-thread messages to the parent
 * and deadlocks whenever wallpaper64.exe's main UI thread is blocked in
 * std::thread::join() or WaitForSingleObject() waiting for that child to exit.
 * Hosting the fake Progman/WorkerW family on a dedicated thread that only
 * pumps messages prevents that AB-BA deadlock.
 */
static DWORD WINAPI progman_window_thread(LPVOID param) {
  HANDLE ready = (HANDLE)param;
  HINSTANCE hinst = GetModuleHandleW(NULL);
  WNDCLASSEXW wc = {0};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = hinst;

  wc.lpszClassName = L"Progman";
  RegisterClassExW(&wc);
  wc.lpszClassName = L"WorkerW";
  RegisterClassExW(&wc);
  wc.lpszClassName = L"SHELLDLL_DefView";
  RegisterClassExW(&wc);

  HWND progman = CreateWindowExW(0, L"Progman", L"Program Manager", WS_POPUP, 0,
                                 0, 0, 0, NULL, NULL, hinst, NULL);
  HWND icon_workerw = CreateWindowExW(0, L"WorkerW", L"", WS_POPUP, 0, 0, 0, 0,
                                      NULL, NULL, hinst, NULL);
  HWND defview = CreateWindowExW(0, L"SHELLDLL_DefView", L"", WS_CHILD, 0, 0, 0,
                                 0, icon_workerw, NULL, hinst, NULL);

  int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  int sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (sw <= 0)
    sw = 1920;
  if (sh <= 0)
    sh = 1080;

  HWND empty_workerw = CreateWindowExW(0, L"WorkerW", L"", WS_POPUP, vx, vy, sw,
                                       sh, NULL, NULL, hinst, NULL);

  g_fake_progman = progman;
  g_fake_icon_workerw = icon_workerw;
  g_fake_defview = defview;
  g_fake_empty_workerw = empty_workerw;

  reassert_workerw_zorder();

  if (ready) {
    SetEvent(ready);
  }

  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    DispatchMessageW(&msg);
  }
  return 0;
}

static void ensure_fake_progman_family(void) {
  if (g_fake_progman && IsWindow(g_fake_progman) && g_fake_empty_workerw &&
      IsWindow(g_fake_empty_workerw)) {
    return;
  }

  while (InterlockedCompareExchange(&g_progman_lock, 1, 0) != 0) {
    Sleep(1);
  }

  if (!(g_fake_progman && IsWindow(g_fake_progman) && g_fake_empty_workerw &&
        IsWindow(g_fake_empty_workerw))) {
    HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE thread =
        CreateThread(NULL, 0, progman_window_thread, ready, 0, NULL);
    if (thread) {
      if (ready) {
        WaitForSingleObject(ready, INFINITE);
      }
      CloseHandle(thread);
    }
    if (ready) {
      CloseHandle(ready);
    }
  }

  InterlockedExchange(&g_progman_lock, 0);
}

void reassert_workerw_zorder(void) {
  if (g_fake_empty_workerw && g_fake_icon_workerw) {
    SetWindowPos(g_fake_empty_workerw, g_fake_icon_workerw, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
}

static HWND WINAPI fake_FindWindowW(LPCWSTR lpClassName, LPCWSTR lpWindowName) {
  if (lpClassName && !IS_INTRESOURCE(lpClassName) && !lpWindowName &&
      lstrcmpW(lpClassName, L"Progman") == 0) {
    ensure_fake_progman_family();
    reassert_workerw_zorder();
    char logbuf[80];
    wsprintfA(logbuf, "fake_FindWindowW: faking Progman, returning %p",
              g_fake_progman);
    debug_log(logbuf);
    return g_fake_progman;
  }

  return real_FindWindowW ? real_FindWindowW(lpClassName, lpWindowName) : NULL;
}

void install_progman_hook(void) {
  if (!running_as_wallpaper64()) {
    return;
  }

  /* before Wallpaper Engine creates its tray icon */
  install_taskbar_theme();

  FARPROC orig = patch_iat(GetModuleHandleW(NULL), "USER32.dll", "FindWindowW",
                           (FARPROC)(void *)fake_FindWindowW);
  real_FindWindowW = (FindWindowW_t)(void *)orig;
  debug_log(orig ? "install_progman_hook: patch_iat FindWindowW OK"
                 : "install_progman_hook: patch_iat FindWindowW NOT FOUND");

  if (!wp_tray_opts_passthrough()) {
    install_tray_hooks();
    install_menu_hooks();

    HANDLE menu_thread =
        CreateThread(NULL, 0, file_trigger_watcher_thread, NULL, 0, NULL);
    if (menu_thread) {
      CloseHandle(menu_thread);
    }
  }

  install_wait_hooks();
  install_spawn_hooks();
  install_cursor_hooks();
  install_window_visibility_hooks();
  install_ui_shadow_suppressor();
  install_wallpaper_tracker();
  install_video_audio_hooks();
  install_native_window_hook();
}
