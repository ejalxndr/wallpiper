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

#include "wallpaper_tracker.h"
#include "imports.h"
#include "libc.h"
#include "pe_iat.h"
#include "util.h"

typedef HANDLE(WINAPI *CreateFileW_t)(LPCWSTR, DWORD, DWORD,
                                      LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                      HANDLE);
typedef HANDLE(WINAPI *CreateFile2_t)(LPCWSTR, DWORD, DWORD, DWORD, LPVOID);

static CreateFileW_t real_CreateFileW;
static CreateFile2_t real_CreateFile2;

static WCHAR g_report_path[MAX_PATH];
static BOOL g_have_report_path;

/* Wallpaper Engine opens "<wallpaper dir>/project.json" once per load of a
 * wallpaper (workshop items and local projects alike) */
static BOOL is_project_json(LPCWSTR path) {
  static const WCHAR suffix[] = L"project.json";
  int len = lstrlenW(path);
  int slen = (int)(sizeof(suffix) / sizeof(suffix[0])) - 1;
  if (len <= slen) {
    return FALSE;
  }
  WCHAR sep = path[len - slen - 1];
  return (sep == L'\\' || sep == L'/') &&
         lstrcmpiW(path + len - slen, suffix) == 0;
}

static volatile LONG g_report_lock;

/* writes the path atomically (temp file + rename) so wallpiperd never reads
 * a partial one */
static void report(LPCWSTR path) {
  char utf8[MAX_PATH * 4];
  int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8) - 1,
                              NULL, NULL);
  if (n <= 1) {
    return;
  }
  utf8[n - 1] = '\n';

  WCHAR tmp[MAX_PATH + 8];
  lstrcpyW(tmp, g_report_path);
  int len = lstrlenW(tmp);
  if (len + 4 >= (int)(sizeof(tmp) / sizeof(tmp[0]))) {
    return;
  }
  tmp[len] = L'.';
  tmp[len + 1] = L't';
  tmp[len + 2] = L'm';
  tmp[len + 3] = L'p';
  tmp[len + 4] = 0;

  while (InterlockedCompareExchange(&g_report_lock, 1, 0) != 0) {
    Sleep(0);
  }
  HANDLE h = real_CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    BOOL ok =
        WriteFile(h, utf8, (DWORD)n, &written, NULL) && written == (DWORD)n;
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp, g_report_path, MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(tmp);
    }
  }
  InterlockedExchange(&g_report_lock, 0);
}

static void on_open(LPCWSTR path) {
  if (g_have_report_path && path && is_project_json(path)) {
    report(path);
  }
}

static HANDLE WINAPI fake_CreateFileW(LPCWSTR name, DWORD access, DWORD share,
                                      LPSECURITY_ATTRIBUTES sa,
                                      DWORD disposition, DWORD flags,
                                      HANDLE templ) {
  HANDLE h =
      real_CreateFileW(name, access, share, sa, disposition, flags, templ);
  if (h != INVALID_HANDLE_VALUE) {
    on_open(name);
  }
  return h;
}

static HANDLE WINAPI fake_CreateFile2(LPCWSTR name, DWORD access, DWORD share,
                                      DWORD disposition, LPVOID params) {
  HANDLE h = real_CreateFile2(name, access, share, disposition, params);
  if (h != INVALID_HANDLE_VALUE) {
    on_open(name);
  }
  return h;
}

static void patch_all(void) {
  FARPROC ignored = NULL;
  patch_iat_all_modules("KERNEL32.dll", "CreateFileW",
                        (FARPROC)(void *)fake_CreateFileW, &ignored);
  ignored = NULL;
  patch_iat_all_modules("KERNEL32.dll", "CreateFile2",
                        (FARPROC)(void *)fake_CreateFile2, &ignored);
}

static DWORD WINAPI repatch_thread(LPVOID param) {
  (void)param;
  /* modules such as mfplat.dll load lazily (on the first video); patch
   * their imports as they appear */
  for (int i = 0;; i++) {
    Sleep(i < 30 ? 2000 : 10000);
    patch_all();
  }
  return 0;
}

void install_wallpaper_tracker(void) {
  HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
  real_CreateFileW = (CreateFileW_t)(void *)GetProcAddress(k32, "CreateFileW");
  real_CreateFile2 = (CreateFile2_t)(void *)GetProcAddress(k32, "CreateFile2");
  if (!real_CreateFileW || !real_CreateFile2) {
    debug_log("wallpaper_tracker: CreateFileW/CreateFile2 not found");
    return;
  }
  g_have_report_path =
      get_env_path(L"WALLPIPER_WALLPAPER_FILE", g_report_path, MAX_PATH);
  if (!g_have_report_path) {
    return;
  }

  patch_all();
  HANDLE thread = CreateThread(NULL, 0, repatch_thread, NULL, 0, NULL);
  if (thread) {
    CloseHandle(thread);
  }
  debug_log("wallpaper_tracker: installed");
}
