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

#include "taskbar_theme.h"
#include "imports.h"
#include "util.h"

typedef void *WP_HKEY;
typedef LONG(WINAPI *RegCreateKeyExW_t)(WP_HKEY key, LPCWSTR subkey,
                                        DWORD reserved, LPWSTR cls,
                                        DWORD options, DWORD sam, void *sa,
                                        WP_HKEY *out, DWORD *disposition);
typedef LONG(WINAPI *RegSetValueExW_t)(WP_HKEY key, LPCWSTR name,
                                       DWORD reserved, DWORD type,
                                       const BYTE *data, DWORD size);
typedef LONG(WINAPI *RegCloseKey_t)(WP_HKEY key);

#define WP_HKEY_CURRENT_USER ((WP_HKEY)(ULONG_PTR)0x80000001)
#define WP_KEY_SET_VALUE 0x0002
#define WP_REG_DWORD 4

void install_taskbar_theme(void) {
  WCHAR value[4];
  DWORD len = GetEnvironmentVariableW(L"WALLPIPER_SYSTEM_LIGHT_THEME", value,
                                      sizeof(value) / sizeof(value[0]));
  if (len != 1 || (value[0] != L'0' && value[0] != L'1')) {
    return;
  }
  DWORD light = value[0] == L'1';

  HMODULE advapi32 = LoadLibraryW(L"advapi32.dll");
  RegCreateKeyExW_t create =
      advapi32 ? (RegCreateKeyExW_t)(void *)GetProcAddress(advapi32,
                                                           "RegCreateKeyExW")
               : NULL;
  RegSetValueExW_t set =
      advapi32
          ? (RegSetValueExW_t)(void *)GetProcAddress(advapi32, "RegSetValueExW")
          : NULL;
  RegCloseKey_t close =
      advapi32 ? (RegCloseKey_t)(void *)GetProcAddress(advapi32, "RegCloseKey")
               : NULL;
  if (!create || !set || !close) {
    debug_log("taskbar_theme: registry functions not found");
    return;
  }

  WP_HKEY key = NULL;
  if (create(WP_HKEY_CURRENT_USER,
             L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\"
             L"Personalize",
             0, NULL, 0, WP_KEY_SET_VALUE, NULL, &key, NULL) != 0) {
    debug_log("taskbar_theme: cannot open the Personalize key");
    return;
  }
  LONG rc = set(key, L"SystemUsesLightTheme", 0, WP_REG_DWORD,
                (const BYTE *)&light, sizeof(light));
  close(key);
  debug_log(rc != 0 ? "taskbar_theme: failed to set SystemUsesLightTheme"
            : light ? "taskbar_theme: light taskbar"
                    : "taskbar_theme: dark taskbar");
}
