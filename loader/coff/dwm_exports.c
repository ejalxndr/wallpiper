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

#include "dwm_exports.h"
#include "window_state.h"

typedef BOOL(WINAPI *DwmIsCompositionEnabled_t)(BOOL *);
typedef HRESULT(WINAPI *DwmGetWindowAttribute_t)(HWND, DWORD, PVOID, DWORD);
typedef HRESULT(WINAPI *DwmSetWindowAttribute_t)(HWND, DWORD, LPCVOID, DWORD);
typedef BOOL(WINAPI *DwmDefWindowProc_t)(HWND, UINT, WPARAM, LPARAM, LRESULT *);

static DwmIsCompositionEnabled_t real_DwmIsCompositionEnabled;
static DwmGetWindowAttribute_t real_DwmGetWindowAttribute;
static DwmSetWindowAttribute_t real_DwmSetWindowAttribute;
static DwmDefWindowProc_t real_DwmDefWindowProc;

void load_real_dwmapi(void) {
  WCHAR path[MAX_PATH];
  DWORD len = GetEnvironmentVariableW(L"WALLPIPER_DWMAPI_ORIG", path, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    return;
  }

  HMODULE real = LoadLibraryW(path);
  if (!real) {
    return;
  }

  real_DwmIsCompositionEnabled =
      (DwmIsCompositionEnabled_t)(void *)GetProcAddress(
          real, "DwmIsCompositionEnabled");
  real_DwmGetWindowAttribute = (DwmGetWindowAttribute_t)(void *)GetProcAddress(
      real, "DwmGetWindowAttribute");
  real_DwmSetWindowAttribute = (DwmSetWindowAttribute_t)(void *)GetProcAddress(
      real, "DwmSetWindowAttribute");
  real_DwmDefWindowProc =
      (DwmDefWindowProc_t)(void *)GetProcAddress(real, "DwmDefWindowProc");
}

WP_DLLEXPORT BOOL WINAPI DwmIsCompositionEnabled(BOOL *pfEnabled) {
  if (real_DwmIsCompositionEnabled) {
    return real_DwmIsCompositionEnabled(pfEnabled);
  }
  if (pfEnabled) {
    *pfEnabled = TRUE;
  }
  return S_OK;
}

WP_DLLEXPORT HRESULT WINAPI DwmGetWindowAttribute(HWND hwnd, DWORD attr,
                                                  PVOID pv, DWORD cb) {
  if (window_state_is_proxy_hwnd(hwnd)) {
    if (attr == DWMWA_CLOAKED && pv && cb == sizeof(DWORD)) {
      *(DWORD *)pv = 0;
      return S_OK;
    }
    if (attr == DWMWA_EXTENDED_FRAME_BOUNDS && pv && cb == sizeof(RECT) &&
        window_state_get_proxy_rect(hwnd, (LPRECT)pv)) {
      return S_OK;
    }
  }
  if (real_DwmGetWindowAttribute) {
    return real_DwmGetWindowAttribute(hwnd, attr, pv, cb);
  }
  return E_NOTIMPL;
}

WP_DLLEXPORT HRESULT WINAPI DwmSetWindowAttribute(HWND hwnd, DWORD attr,
                                                  LPCVOID pv, DWORD cb) {
  if (real_DwmSetWindowAttribute) {
    return real_DwmSetWindowAttribute(hwnd, attr, pv, cb);
  }
  return E_NOTIMPL;
}

WP_DLLEXPORT BOOL WINAPI DwmDefWindowProc(HWND hwnd, UINT msg, WPARAM wparam,
                                          LPARAM lparam, LRESULT *result) {
  if (real_DwmDefWindowProc) {
    return real_DwmDefWindowProc(hwnd, msg, wparam, lparam, result);
  }
  return FALSE;
}
