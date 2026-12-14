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

#include "ui_shadow.h"

#include "util.h"
#include "windows.h"

#define SHADOW_EX_STYLE (WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)

static BOOL is_wallpaperui_process(DWORD pid) {
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) {
    return FALSE;
  }
  WCHAR path[MAX_PATH];
  DWORD len = MAX_PATH;
  BOOL ok = QueryFullProcessImageNameW(proc, 0, path, &len);
  CloseHandle(proc);
  return ok && wide_contains_ci(path, L"wallpaperui.exe");
}

static BOOL is_ui_shadow_window(HWND hwnd) {
  LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if (!(style & WS_POPUP) || (style & WS_CAPTION) == WS_CAPTION) {
    return FALSE;
  }
  if ((ex_style & SHADOW_EX_STYLE) != SHADOW_EX_STYLE) {
    return FALSE;
  }
  if (!GetWindow(hwnd, GW_OWNER)) {
    return FALSE;
  }

  DWORD pid = 0;
  if (!GetWindowThreadProcessId(hwnd, &pid) || !pid) {
    return FALSE;
  }
  return is_wallpaperui_process(pid);
}

static void hide_if_ui_shadow(HWND hwnd) {
  if (!hwnd || !IsWindowVisible(hwnd) || !is_ui_shadow_window(hwnd)) {
    return;
  }
  /* Async: the window belongs to another process, never block on it. */
  ShowWindowAsync(hwnd, SW_HIDE);
}

static void CALLBACK on_win_event(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                                  LONG id_object, LONG id_child,
                                  DWORD event_thread, DWORD event_time) {
  (void)hook;
  (void)event;
  (void)id_child;
  (void)event_thread;
  (void)event_time;
  if (id_object != OBJID_WINDOW) {
    return;
  }
  hide_if_ui_shadow(hwnd);
}

static INT_PTR CALLBACK enum_hide_cb(HWND hwnd, LPARAM lparam) {
  (void)lparam;
  hide_if_ui_shadow(hwnd);
  return TRUE;
}

static DWORD WINAPI ui_shadow_thread(LPVOID param) {
  (void)param;

  /* Out-of-context hooks are delivered to this thread's message queue. */
  HWINEVENTHOOK hook =
      SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, NULL, on_win_event,
                      0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  if (!hook) {
    debug_log("ui_shadow: SetWinEventHook failed");
    return 1;
  }
  debug_log("ui_shadow: suppressing wallpaperui.exe shadow popups");

  /* Catch shadows that were shown before the hook existed. */
  EnumWindows(enum_hide_cb, 0);

  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    DispatchMessageW(&msg);
  }
  return 0;
}

void install_ui_shadow_suppressor(void) {
  HANDLE thread = CreateThread(NULL, 0, ui_shadow_thread, NULL, 0, NULL);
  if (thread) {
    CloseHandle(thread);
  }
}
