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

#include "waitobj.h"
#include "imports.h"
#include "libc.h"
#include "pe_iat.h"
#include "util.h"

typedef struct wp_wait_object_s {
  HANDLE target;
  HANDLE cancel_event;
  HANDLE thread;
  DWORD thread_id;
  WAITORTIMERCALLBACK callback;
  PVOID context;
  DWORD timeout_ms;
  ULONG flags;
  volatile LONG cancelled;
  volatile LONG completed;
  volatile LONG refs;
  volatile LONGLONG completion_event;
} wp_wait_object_t;

#define WP_MAX_ACTIVE_WAITS 64
static wp_wait_object_t *g_active_waits[WP_MAX_ACTIVE_WAITS];
static volatile LONG g_active_waits_lock;

typedef BOOL(WINAPI *TerminateProcess_t)(HANDLE, UINT);
static TerminateProcess_t real_TerminateProcess;
typedef DWORD(WINAPI *WaitForSingleObject_t)(HANDLE, DWORD);
static WaitForSingleObject_t real_WaitForSingleObject;

#define WP_QS_SENDMESSAGE 0x0040
#define WP_PM_NOREMOVE 0x0000
#define WP_PM_QS_SENDMESSAGE (WP_QS_SENDMESSAGE << 16)

static void active_waits_lock(void) {
  while (InterlockedCompareExchange(&g_active_waits_lock, 1, 0) != 0) {
    Sleep(0);
  }
}

static void active_waits_unlock(void) {
  InterlockedExchange(&g_active_waits_lock, 0);
}

static void active_waits_add(wp_wait_object_t *w) {
  active_waits_lock();
  for (int i = 0; i < WP_MAX_ACTIVE_WAITS; i++) {
    if (!g_active_waits[i]) {
      g_active_waits[i] = w;
      break;
    }
  }
  active_waits_unlock();
}

static void active_waits_remove(wp_wait_object_t *w) {
  active_waits_lock();
  for (int i = 0; i < WP_MAX_ACTIVE_WAITS; i++) {
    if (g_active_waits[i] == w) {
      g_active_waits[i] = NULL;
      break;
    }
  }
  active_waits_unlock();
}

static BOOL active_waits_has_target(HANDLE h) {
  if (!h || h == INVALID_HANDLE_VALUE) {
    return FALSE;
  }
  BOOL found = FALSE;
  active_waits_lock();
  for (int i = 0; i < WP_MAX_ACTIVE_WAITS; i++) {
    if (g_active_waits[i] && g_active_waits[i]->target == h) {
      found = TRUE;
      break;
    }
  }
  active_waits_unlock();
  return found;
}

static void signal_completion_event(wp_wait_object_t *w) {
  HANDLE ev = (HANDLE)(ULONG_PTR)InterlockedExchange64(&w->completion_event, 0);
  if (ev) {
    SetEvent(ev);
  }
}

static void wait_object_release(wp_wait_object_t *w) {
  if (InterlockedDecrement(&w->refs) == 0) {
    if (w->thread) {
      CloseHandle(w->thread);
    }
    if (w->cancel_event) {
      CloseHandle(w->cancel_event);
    }
    free(w);
  }
}

static DWORD WINAPI wait_thread_proc(LPVOID param) {
  wp_wait_object_t *w = (wp_wait_object_t *)param;
  HANDLE handles[2] = {w->cancel_event, w->target};
  char logbuf[128];

  for (;;) {
    if (InterlockedCompareExchange(&w->cancelled, 0, 0)) {
      debug_log("waiter_thread_proc: cancelled, exiting");
      break;
    }

    DWORD result = WaitForMultipleObjects(2, handles, FALSE, w->timeout_ms);
    if (result == WAIT_OBJECT_0) {
      debug_log("waiter_thread_proc: cancel event signaled, exiting");
      break;
    }

    if (result == WAIT_OBJECT_0 + 1) {
      if (InterlockedCompareExchange(&w->cancelled, 0, 0)) {
        debug_log("waiter_thread_proc: cancelled while signaling, exiting");
        break;
      }

      DWORD exit_code = 0;
      BOOL got_exit_code = GetExitCodeProcess(w->target, &exit_code);
      wsprintfA(logbuf,
                "waiter_thread_proc: GetExitCodeProcess=%d exitCode=%lu",
                got_exit_code, (unsigned long)exit_code);
      debug_log(logbuf);

      debug_log("waiter_thread_proc: calling callback (signaled)");
      w->callback(w->context, FALSE);
      debug_log("waiter_thread_proc: callback returned (signaled)");
      break;
    }

    if (result == WAIT_TIMEOUT) {
      if (InterlockedCompareExchange(&w->cancelled, 0, 0)) {
        debug_log("waiter_thread_proc: cancelled on timeout, exiting");
        break;
      }
      debug_log("waiter_thread_proc: calling callback (timeout)");
      w->callback(w->context, TRUE);
      debug_log("waiter_thread_proc: callback returned (timeout)");
      if (w->flags & WT_EXECUTEONLYONCE) {
        break;
      }
      continue;
    }

    wsprintfA(logbuf, "waiter_thread_proc: wait ended with result=%lu",
              (unsigned long)result);
    debug_log(logbuf);
    break;
  }

  InterlockedExchange(&w->completed, 1);
  signal_completion_event(w);
  debug_log("waiter_thread_proc: exiting");
  wait_object_release(w);
  return 0;
}

static BOOL WINAPI fake_RegisterWaitForSingleObject(
    PHANDLE phNewWaitObject, HANDLE hObject, WAITORTIMERCALLBACK Callback,
    PVOID Context, ULONG dwMilliseconds, ULONG dwFlags) {
  if (!phNewWaitObject || !Callback) {
    return FALSE;
  }

  wp_wait_object_t *w = (wp_wait_object_t *)calloc(1, sizeof(wp_wait_object_t));
  if (!w) {
    return FALSE;
  }
  w->cancel_event = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!w->cancel_event) {
    free(w);
    return FALSE;
  }

  w->target = hObject;
  w->callback = Callback;
  w->context = Context;
  w->timeout_ms = dwMilliseconds;
  w->flags = dwFlags;
  w->refs = 2; /* one for the wait thread, one for UnregisterWait(Ex) */

  w->thread = CreateThread(NULL, 0, wait_thread_proc, w, 0, &w->thread_id);
  if (!w->thread) {
    CloseHandle(w->cancel_event);
    free(w);
    return FALSE;
  }

  active_waits_add(w);
  *phNewWaitObject = (HANDLE)w;
  debug_log("fake_RegisterWaitForSingleObject: registered");
  return TRUE;
}

static BOOL WINAPI fake_UnregisterWaitEx(HANDLE WaitHandle,
                                         HANDLE CompletionEvent) {
  if (!WaitHandle || WaitHandle == INVALID_HANDLE_VALUE) {
    return FALSE;
  }
  wp_wait_object_t *w = (wp_wait_object_t *)WaitHandle;
  active_waits_remove(w);
  InterlockedExchange(&w->cancelled, 1);
  SetEvent(w->cancel_event);

  if (CompletionEvent == INVALID_HANDLE_VALUE) {
    if (GetCurrentThreadId() != w->thread_id) {
      WaitForSingleObject(w->thread, INFINITE);
    }
  } else if (CompletionEvent != NULL) {
    InterlockedExchange64(&w->completion_event,
                          (LONGLONG)(ULONG_PTR)CompletionEvent);
    if (InterlockedCompareExchange(&w->completed, 0, 0) != 0) {
      signal_completion_event(w);
    }
  }

  debug_log("fake_UnregisterWait: cancelled");
  wait_object_release(w);
  return TRUE;
}

static BOOL WINAPI fake_UnregisterWait(HANDLE WaitHandle) {
  return fake_UnregisterWaitEx(WaitHandle, NULL);
}

/*
 * Wallpaper Engine stops a stubborn webwallpaper64.exe with:
 *   KillProcess() -> TerminateProcess(hProcess, -1)
 *   Update()      -> checks and clears this->exited
 *   StopProcess() -> UnregisterWaitEx(hWait, -1), CloseHandle(hProcess)
 *                    (does NOT clear this->exited)
 * If our wait thread wakes up after TerminateProcess and sets this->exited = 1
 * between Update() and StopProcess()'s UnregisterWaitEx, the next web
 * wallpaper launched on the same ProcessWatcher inherits stale exited == 1,
 * logs "exited with code 259 (STILL_ACTIVE)", closes its handle, and orphans
 * the live webwallpaper64.exe holding the monitor cache lock.
 * Cancelling and joining any waiter watching hProcess before terminating it
 * prevents that race, and waiting briefly for hProcess to exit ensures CEF's
 * cache lock is released before the replacement starts.
 */
static BOOL WINAPI fake_TerminateProcess(HANDLE hProcess, UINT uExitCode) {
  BOOL external_proc = hProcess && hProcess != INVALID_HANDLE_VALUE &&
                       hProcess != GetCurrentProcess();
  if (external_proc) {
    wp_wait_object_t *matched[WP_MAX_ACTIVE_WAITS];
    int nmatched = 0;

    active_waits_lock();
    for (int i = 0; i < WP_MAX_ACTIVE_WAITS; i++) {
      wp_wait_object_t *w = g_active_waits[i];
      if (w && w->target == hProcess) {
        InterlockedIncrement(&w->refs);
        InterlockedExchange(&w->cancelled, 1);
        SetEvent(w->cancel_event);
        matched[nmatched++] = w;
      }
    }
    active_waits_unlock();

    DWORD self_tid = GetCurrentThreadId();
    for (int i = 0; i < nmatched; i++) {
      if (self_tid != matched[i]->thread_id) {
        WaitForSingleObject(matched[i]->thread, INFINITE);
      }
      wait_object_release(matched[i]);
    }
  }

  BOOL ok = real_TerminateProcess ? real_TerminateProcess(hProcess, uExitCode)
                                  : FALSE;
  if (ok && external_proc) {
    WaitForSingleObject(hProcess, 1000);
  }
  return ok;
}

/*
 * When Wallpaper Engine stops webwallpaper64.exe it sends an IPC shutdown
 * message and blocks on WaitForSingleObject(hProcess, 3000) on the UI thread.
 * During teardown webwallpaper64.exe calls SetParent(browserHwnd, NULL) on its
 * child of WE's -parenthwnd, which under Wine sends a synchronous cross-process
 * message back to WE's UI thread. Pumping only incoming sent messages
 * (QS_SENDMESSAGE + PM_NOREMOVE, never posted messages) lets webwallpaper64.exe
 * detach and exit cleanly in ~150 ms instead of stalling for the full 3 s
 * timeout and getting killed via TerminateProcess.
 */
static DWORD WINAPI fake_WaitForSingleObject(HANDLE hHandle,
                                             DWORD dwMilliseconds) {
  if (dwMilliseconds == 0 || !active_waits_has_target(hHandle)) {
    return real_WaitForSingleObject
               ? real_WaitForSingleObject(hHandle, dwMilliseconds)
               : WAIT_FAILED;
  }

  DWORD start = GetTickCount();
  for (;;) {
    DWORD remaining = dwMilliseconds;
    if (dwMilliseconds != INFINITE) {
      DWORD elapsed = GetTickCount() - start;
      if (elapsed >= dwMilliseconds) {
        return WAIT_TIMEOUT;
      }
      remaining = dwMilliseconds - elapsed;
    }

    DWORD res = MsgWaitForMultipleObjects(1, &hHandle, FALSE, remaining,
                                          WP_QS_SENDMESSAGE);
    if (res == WAIT_OBJECT_0 + 1) {
      MSG msg;
      PeekMessageW(&msg, NULL, 0, 0, WP_PM_NOREMOVE | WP_PM_QS_SENDMESSAGE);
      continue;
    }
    return res;
  }
}

void install_wait_hooks(void) {
  FARPROC orig_register = patch_iat(GetModuleHandleW(NULL), "KERNEL32.dll",
                                    "RegisterWaitForSingleObject",
                                    (FARPROC)fake_RegisterWaitForSingleObject);
  debug_log(orig_register
                ? "install_wait_hooks: patch_iat RegisterWaitForSingleObject OK"
                : "install_wait_hooks: patch_iat RegisterWaitForSingleObject "
                  "NOT FOUND");

  FARPROC orig_unregister =
      patch_iat(GetModuleHandleW(NULL), "KERNEL32.dll", "UnregisterWait",
                (FARPROC)fake_UnregisterWait);
  debug_log(orig_unregister
                ? "install_wait_hooks: patch_iat UnregisterWait OK"
                : "install_wait_hooks: patch_iat UnregisterWait NOT FOUND");

  FARPROC orig_unregister_ex =
      patch_iat(GetModuleHandleW(NULL), "KERNEL32.dll", "UnregisterWaitEx",
                (FARPROC)fake_UnregisterWaitEx);
  debug_log(orig_unregister_ex
                ? "install_wait_hooks: patch_iat UnregisterWaitEx OK"
                : "install_wait_hooks: patch_iat UnregisterWaitEx NOT FOUND");

  FARPROC orig_terminate =
      patch_iat(GetModuleHandleW(NULL), "KERNEL32.dll", "TerminateProcess",
                (FARPROC)fake_TerminateProcess);
  real_TerminateProcess = (TerminateProcess_t)(void *)orig_terminate;
  debug_log(orig_terminate
                ? "install_wait_hooks: patch_iat TerminateProcess OK"
                : "install_wait_hooks: patch_iat TerminateProcess NOT FOUND");

  real_WaitForSingleObject = WaitForSingleObject;
  FARPROC orig_wait =
      patch_iat(GetModuleHandleW(NULL), "KERNEL32.dll", "WaitForSingleObject",
                (FARPROC)fake_WaitForSingleObject);
  if (orig_wait) {
    real_WaitForSingleObject = (WaitForSingleObject_t)(void *)orig_wait;
  }
  debug_log(
      orig_wait
          ? "install_wait_hooks: patch_iat WaitForSingleObject OK"
          : "install_wait_hooks: patch_iat WaitForSingleObject NOT FOUND");
}
