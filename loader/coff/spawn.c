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

#include "spawn.h"
#include "imports.h"
#include "libc.h"
#include "pe_iat.h"
#include "util.h"

typedef BOOL(WINAPI *CreateProcessA_t)(LPCSTR, LPSTR, LPSECURITY_ATTRIBUTES,
                                       LPSECURITY_ATTRIBUTES, BOOL, DWORD,
                                       LPVOID, LPCSTR, LPSTARTUPINFOA,
                                       LPPROCESS_INFORMATION);
typedef BOOL(WINAPI *CreateProcessW_t)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES,
                                       LPSECURITY_ATTRIBUTES, BOOL, DWORD,
                                       LPVOID, LPCWSTR, LPSTARTUPINFOW,
                                       LPPROCESS_INFORMATION);

static CreateProcessA_t real_CreateProcessA;
static CreateProcessW_t real_CreateProcessW;

/*
 * Extra switches for Wallpaper Engine's CEF processes:
 *
 * wallpaperui.exe:
 *   --no-sandbox: Chromium's sandbox broker calls
 *     USERENV!DeriveAppContainerSidFromAppContainerName (delay-loaded) when it
 *     launches certain child processes. Wine doesn't implement it, so the
 *     delay-load helper raises 0xC06D007F and the whole UI crashes a few
 *     minutes in. Without the sandbox, that path is never taken.
 *   --force-device-scale-factor: from WALLPIPER_WE_UI_SCALE_FACTOR.
 *
 * webwallpaper64.exe:
 *   --no-sandbox: same 0xC06D007F crash in Chromium's sandbox broker.
 *   --disable-direct-composition: otherwise the GPU process presents through
 *     DirectComposition, which never reaches a Vulkan swapchain under DXVK, so
 *     the capture layer sees no frames. Without it Chromium falls back to a
 *     plain DXGI HWND swapchain.
 *
 * Returns a malloc'd command line, or NULL if nothing needs adding. Built on
 * the heap because WE passes a long -monitormap JSON and wsprintf would
 * silently truncate at 1024 characters.
 */
#define WP_CEF_SWITCHES_MAX 128

static size_t ui_switches(BOOL has_no_sandbox, char out[WP_CEF_SWITCHES_MAX]) {
  size_t n = 0;
  out[0] = '\0';

  char scale[32];
  DWORD scale_len = GetEnvironmentVariableA("WALLPIPER_WE_UI_SCALE_FACTOR",
                                            scale, sizeof(scale));
  if (scale_len > 0 && scale_len < sizeof(scale)) {
    n += (size_t)wsprintfA(out + n, " --force-device-scale-factor=%s", scale);
  }
  if (!has_no_sandbox) {
    n += (size_t)wsprintfA(out + n, " --no-sandbox");
  }
  return n;
}

static size_t web_switches(BOOL has_no_sandbox, BOOL has_disable_dcomp,
                           char out[WP_CEF_SWITCHES_MAX]) {
  size_t n = 0;
  out[0] = '\0';

  if (!has_no_sandbox) {
    n += (size_t)wsprintfA(out + n, " --no-sandbox");
  }
  if (!has_disable_dcomp) {
    n += (size_t)wsprintfA(out + n, " --disable-direct-composition");
  }
  return n;
}

static LPSTR append_switches_a(LPCSTR orig, const char *extra,
                               size_t extra_len) {
  if (extra_len == 0) {
    return NULL;
  }
  size_t len = (size_t)lstrlenA(orig);
  char *buf = (char *)malloc(len + extra_len + 1);
  if (!buf) {
    return NULL;
  }
  memcpy(buf, orig, len);
  memcpy(buf + len, extra, extra_len + 1);
  return buf;
}

static LPWSTR append_switches_w(LPCWSTR orig, const char *extra,
                                size_t extra_len) {
  if (extra_len == 0) {
    return NULL;
  }
  size_t len = (size_t)lstrlenW(orig);
  WCHAR *buf = (WCHAR *)malloc((len + extra_len + 1) * sizeof(WCHAR));
  if (!buf) {
    return NULL;
  }
  memcpy(buf, orig, len * sizeof(WCHAR));
  /* switches are plain ASCII */
  for (size_t i = 0; i <= extra_len; i++) {
    buf[len + i] = (WCHAR)(unsigned char)extra[i];
  }
  return buf;
}

static LPSTR build_ui_cmdline_a(LPCSTR orig) {
  char extra[WP_CEF_SWITCHES_MAX];
  size_t extra_len = ui_switches(ansi_contains_ci(orig, "--no-sandbox"), extra);
  return append_switches_a(orig, extra, extra_len);
}

static LPWSTR build_ui_cmdline_w(LPCWSTR orig) {
  char extra[WP_CEF_SWITCHES_MAX];
  size_t extra_len =
      ui_switches(wide_contains_ci(orig, L"--no-sandbox"), extra);
  return append_switches_w(orig, extra, extra_len);
}

static LPSTR build_web_cmdline_a(LPCSTR orig) {
  char extra[WP_CEF_SWITCHES_MAX];
  size_t extra_len = web_switches(
      ansi_contains_ci(orig, "--no-sandbox"),
      ansi_contains_ci(orig, "--disable-direct-composition"), extra);
  return append_switches_a(orig, extra, extra_len);
}

static LPWSTR build_web_cmdline_w(LPCWSTR orig) {
  char extra[WP_CEF_SWITCHES_MAX];
  size_t extra_len = web_switches(
      wide_contains_ci(orig, L"--no-sandbox"),
      wide_contains_ci(orig, L"--disable-direct-composition"), extra);
  return append_switches_w(orig, extra, extra_len);
}

static BOOL WINAPI fake_CreateProcessA(
    LPCSTR lpApplicationName, LPSTR lpCommandLine,
    LPSECURITY_ATTRIBUTES lpProcessAttributes,
    LPSECURITY_ATTRIBUTES lpThreadAttributes, BOOL bInheritHandles,
    DWORD dwCreationFlags, LPVOID lpEnvironment, LPCSTR lpCurrentDirectory,
    LPSTARTUPINFOA lpStartupInfo, LPPROCESS_INFORMATION lpProcessInformation) {
  char *patched_cmdline = NULL;
  BOOL is_wallpaperui =
      (lpApplicationName &&
       ansi_contains_ci(lpApplicationName, "wallpaperui.exe")) ||
      (lpCommandLine && ansi_contains_ci(lpCommandLine, "wallpaperui.exe"));
  BOOL is_webwallpaper =
      (lpApplicationName &&
       ansi_contains_ci(lpApplicationName, "webwallpaper64.exe")) ||
      (lpCommandLine && ansi_contains_ci(lpCommandLine, "webwallpaper64.exe"));
  if (is_wallpaperui && lpCommandLine) {
    patched_cmdline = build_ui_cmdline_a(lpCommandLine);
    if (patched_cmdline) {
      lpCommandLine = patched_cmdline;
    }
  } else if (is_webwallpaper && lpCommandLine) {
    patched_cmdline = build_web_cmdline_a(lpCommandLine);
    if (patched_cmdline) {
      lpCommandLine = patched_cmdline;
    }
  }

  BOOL ok = real_CreateProcessA
                ? real_CreateProcessA(lpApplicationName, lpCommandLine,
                                      lpProcessAttributes, lpThreadAttributes,
                                      bInheritHandles, dwCreationFlags,
                                      lpEnvironment, lpCurrentDirectory,
                                      lpStartupInfo, lpProcessInformation)
                : FALSE;
  DWORD err = ok ? 0 : GetLastError();

  char logbuf[1024];
  wsprintfA(
      logbuf,
      "fake_CreateProcessA: app=%s cmdline=%s cwd=%s -> ok=%d err=%lu pid=%lu",
      lpApplicationName ? lpApplicationName : "(null)",
      lpCommandLine ? lpCommandLine : "(null)",
      lpCurrentDirectory ? lpCurrentDirectory : "(null)", ok,
      (unsigned long)err,
      ok ? (unsigned long)lpProcessInformation->dwProcessId : 0);
  spawn_dump_log(logbuf);
  free(patched_cmdline);

  return ok;
}

static BOOL WINAPI fake_CreateProcessW(
    LPCWSTR lpApplicationName, LPWSTR lpCommandLine,
    LPSECURITY_ATTRIBUTES lpProcessAttributes,
    LPSECURITY_ATTRIBUTES lpThreadAttributes, BOOL bInheritHandles,
    DWORD dwCreationFlags, LPVOID lpEnvironment, LPCWSTR lpCurrentDirectory,
    LPSTARTUPINFOW lpStartupInfo, LPPROCESS_INFORMATION lpProcessInformation) {
  WCHAR *patched_cmdline = NULL;
  BOOL is_wallpaperui =
      (lpApplicationName &&
       wide_contains_ci(lpApplicationName, L"wallpaperui.exe")) ||
      (lpCommandLine && wide_contains_ci(lpCommandLine, L"wallpaperui.exe"));
  BOOL is_webwallpaper =
      (lpApplicationName &&
       wide_contains_ci(lpApplicationName, L"webwallpaper64.exe")) ||
      (lpCommandLine && wide_contains_ci(lpCommandLine, L"webwallpaper64.exe"));
  if (is_wallpaperui && lpCommandLine) {
    patched_cmdline = build_ui_cmdline_w(lpCommandLine);
    if (patched_cmdline) {
      lpCommandLine = patched_cmdline;
    }
  } else if (is_webwallpaper && lpCommandLine) {
    patched_cmdline = build_web_cmdline_w(lpCommandLine);
    if (patched_cmdline) {
      lpCommandLine = patched_cmdline;
    }
  }

  BOOL ok = real_CreateProcessW
                ? real_CreateProcessW(lpApplicationName, lpCommandLine,
                                      lpProcessAttributes, lpThreadAttributes,
                                      bInheritHandles, dwCreationFlags,
                                      lpEnvironment, lpCurrentDirectory,
                                      lpStartupInfo, lpProcessInformation)
                : FALSE;
  DWORD err = ok ? 0 : GetLastError();

  char app_buf[MAX_PATH];
  char cmd_buf[512];
  char cwd_buf[MAX_PATH];
  app_buf[0] = 0;
  cmd_buf[0] = 0;
  cwd_buf[0] = 0;
  if (lpApplicationName)
    WideCharToMultiByte(CP_ACP, 0, lpApplicationName, -1, app_buf,
                        sizeof(app_buf), NULL, NULL);
  if (lpCommandLine)
    WideCharToMultiByte(CP_ACP, 0, lpCommandLine, -1, cmd_buf, sizeof(cmd_buf),
                        NULL, NULL);
  if (lpCurrentDirectory)
    WideCharToMultiByte(CP_ACP, 0, lpCurrentDirectory, -1, cwd_buf,
                        sizeof(cwd_buf), NULL, NULL);

  char logbuf[1024];
  wsprintfA(
      logbuf,
      "fake_CreateProcessW: app=%s cmdline=%s cwd=%s -> ok=%d err=%lu pid=%lu",
      app_buf[0] ? app_buf : "(null)", cmd_buf[0] ? cmd_buf : "(null)",
      cwd_buf[0] ? cwd_buf : "(null)", ok, (unsigned long)err,
      ok ? (unsigned long)lpProcessInformation->dwProcessId : 0);
  spawn_dump_log(logbuf);
  free(patched_cmdline);

  return ok;
}

void install_spawn_hooks(void) {
  real_CreateProcessA = (CreateProcessA_t)(void *)patch_iat(
      GetModuleHandleW(NULL), "KERNEL32.dll", "CreateProcessA",
      (FARPROC)fake_CreateProcessA);
  real_CreateProcessW = (CreateProcessW_t)(void *)patch_iat(
      GetModuleHandleW(NULL), "KERNEL32.dll", "CreateProcessW",
      (FARPROC)fake_CreateProcessW);

  debug_log(real_CreateProcessA
                ? "install_spawn_hooks: patch_iat CreateProcessA OK"
                : "install_spawn_hooks: patch_iat CreateProcessA NOT FOUND");
  debug_log(real_CreateProcessW
                ? "install_spawn_hooks: patch_iat CreateProcessW OK"
                : "install_spawn_hooks: patch_iat CreateProcessW NOT FOUND");
}
