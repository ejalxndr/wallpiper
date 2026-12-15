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

#include "tray.h"
#include "cursor.h"
#include "pe_iat.h"
#include "util.h"
#include <stdlib.h>

UINT32 g_tray_uid;
UINT32 g_tray_callback_msg;
volatile LONG g_tray_icon_version_4;

/* 32-bit BGRA pixels of an icon (top-down); free with free() */
static BYTE *icon_pixels(HICON icon, int *out_width, int *out_height) {
  ICONINFO info;
  if (!GetIconInfo(icon, &info)) {
    debug_log("icon_pixels: GetIconInfo failed");
    return NULL;
  }

  BITMAP bmp;
  BYTE *pixels = NULL;
  int width = 0, height = 0;
  if (info.hbmColor && GetObjectW((HGDIOBJ)info.hbmColor, sizeof(bmp), &bmp)) {
    width = bmp.bmWidth;
    height = bmp.bmHeight;
    pixels = (BYTE *)malloc((size_t)width * (size_t)height * 4);
  } else {
    debug_log("icon_pixels: GetObject(hbmColor) failed");
  }

  if (pixels) {
    BITMAPINFO bi;
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bi.bmiHeader.biSizeImage = 0;
    bi.bmiHeader.biXPelsPerMeter = 0;
    bi.bmiHeader.biYPelsPerMeter = 0;
    bi.bmiHeader.biClrUsed = 0;
    bi.bmiHeader.biClrImportant = 0;

    HDC hdc = GetDC(NULL);
    int got =
        GetDIBits(hdc, info.hbmColor, 0, height, pixels, &bi, DIB_RGB_COLORS);
    ReleaseDC(NULL, hdc);
    if (got == 0) {
      debug_log("icon_pixels: GetDIBits failed");
      free(pixels);
      pixels = NULL;
    }
  }

  if (info.hbmColor)
    DeleteObject((HGDIOBJ)info.hbmColor);
  if (info.hbmMask)
    DeleteObject((HGDIOBJ)info.hbmMask);
  *out_width = width;
  *out_height = height;
  return pixels;
}

/* writes the icon file read by wallpiperd: "TRAY" header, tooltip, pixels */
static BOOL write_icon_file(const WCHAR *path, PNOTIFYICONDATAW nid,
                            const BYTE *pixels, int width, int height) {
  char tooltip[128];
  int tooltip_len = 0;
  if (nid) {
    tooltip_len = WideCharToMultiByte(CP_UTF8, 0, nid->szTip, -1, tooltip,
                                      sizeof(tooltip), NULL, NULL);
    tooltip_len = tooltip_len > 0 ? tooltip_len - 1 : 0;
  }

  HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    debug_log("write_icon_file: failed to open icon file for write");
    return FALSE;
  }

  UINT32 magic = 0x59415254;
  UINT32 version = 1;
  UINT64 hwnd64 = nid ? (UINT64)(ULONG_PTR)nid->hWnd : 0;
  UINT32 uid = nid ? nid->uID : 0;
  UINT32 callback_msg = nid ? nid->uCallbackMessage : 0;
  INT32 w32 = width, h32 = height;
  UINT32 tlen = (UINT32)tooltip_len;
  DWORD pixel_bytes = (DWORD)(width * height * 4);

  DWORD written;
  WriteFile(h, &magic, 4, &written, NULL);
  WriteFile(h, &version, 4, &written, NULL);
  WriteFile(h, &hwnd64, 8, &written, NULL);
  WriteFile(h, &uid, 4, &written, NULL);
  WriteFile(h, &callback_msg, 4, &written, NULL);
  WriteFile(h, &w32, 4, &written, NULL);
  WriteFile(h, &h32, 4, &written, NULL);
  WriteFile(h, &tlen, 4, &written, NULL);
  if (tooltip_len > 0) {
    WriteFile(h, tooltip, (DWORD)tooltip_len, &written, NULL);
  }
  WriteFile(h, pixels, pixel_bytes, &written, NULL);
  CloseHandle(h);
  return TRUE;
}

typedef BOOL(CALLBACK *ENUMRESNAMEPROCW_t)(HMODULE, LPCWSTR, LPWSTR, LONG_PTR);
typedef BOOL(WINAPI *EnumResourceNamesW_t)(HMODULE, LPCWSTR, ENUMRESNAMEPROCW_t,
                                           LONG_PTR);
typedef HANDLE(WINAPI *LoadImageW_t)(HINSTANCE, LPCWSTR, UINT, int, int, UINT);
typedef BOOL(WINAPI *DestroyIcon_t)(HICON);

#define WP_RT_GROUP_ICON ((LPCWSTR)(ULONG_PTR)14)
#define WP_IMAGE_ICON 1
#define WP_HIRES_ICON_SIZE 256

static BOOL CALLBACK first_icon_group(HMODULE module, LPCWSTR type, LPWSTR name,
                                      LONG_PTR param) {
  (void)module;
  (void)type;
  *(LPWSTR *)param = name;
  return FALSE; /* the first group is the application icon */
}

/* Wallpaper Engine's tray icon only exists at 16 and 32 px. Its application
 * icon (the executable's first icon group) carries the same glyph at 256
 * px; wallpiperd derives a sharp tray icon from it. Written once. */
static void write_hires_icon_file(void) {
  static volatile LONG written;
  WCHAR path[MAX_PATH];
  if (InterlockedCompareExchange(&written, 1, 0) != 0 ||
      GetEnvironmentVariableW(L"WALLPIPER_TRAY_HIRES_ICON_FILE", path,
                              MAX_PATH) == 0) {
    return;
  }

  HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
  HMODULE u32 = GetModuleHandleW(L"user32.dll");
  EnumResourceNamesW_t enum_names =
      (EnumResourceNamesW_t)(void *)GetProcAddress(k32, "EnumResourceNamesW");
  LoadImageW_t load_image =
      u32 ? (LoadImageW_t)(void *)GetProcAddress(u32, "LoadImageW") : NULL;
  DestroyIcon_t destroy_icon =
      u32 ? (DestroyIcon_t)(void *)GetProcAddress(u32, "DestroyIcon") : NULL;
  if (!enum_names || !load_image || !destroy_icon) {
    debug_log("write_hires_icon_file: missing imports");
    return;
  }

  HMODULE exe = GetModuleHandleW(NULL);
  LPWSTR group = NULL;
  enum_names(exe, WP_RT_GROUP_ICON, first_icon_group, (LONG_PTR)&group);
  if (!group) {
    debug_log("write_hires_icon_file: no icon group");
    return;
  }
  /* named groups' strings are only valid during the enumeration, but the
   * first group of Wallpaper Engine (and most executables) is numbered */
  HICON icon = (HICON)load_image(exe, group, WP_IMAGE_ICON, WP_HIRES_ICON_SIZE,
                                 WP_HIRES_ICON_SIZE, 0);
  if (!icon) {
    debug_log("write_hires_icon_file: LoadImageW failed");
    return;
  }
  int width = 0, height = 0;
  BYTE *pixels = icon_pixels(icon, &width, &height);
  destroy_icon(icon);
  if (!pixels) {
    return;
  }
  if (write_icon_file(path, NULL, pixels, width, height)) {
    char logbuf[96];
    wsprintfA(logbuf, "write_hires_icon_file: wrote %dx%d icon", width, height);
    debug_log(logbuf);
  }
  free(pixels);
}

static void write_tray_icon_file(PNOTIFYICONDATAW nid) {
  WCHAR path[MAX_PATH];
  if (GetEnvironmentVariableW(L"WALLPIPER_TRAY_ICON_FILE", path, MAX_PATH) ==
      0) {
    return;
  }
  if (!(nid->uFlags & NIF_ICON) || !nid->hIcon) {
    return;
  }

  /* before the tray icon file, so wallpiperd finds it when that changes */
  write_hires_icon_file();

  int width = 0, height = 0;
  BYTE *pixels = icon_pixels(nid->hIcon, &width, &height);
  if (!pixels) {
    return;
  }
  BOOL ok = write_icon_file(path, nid, pixels, width, height);
  free(pixels);
  if (!ok) {
    return;
  }

  g_tray_hwnd = (UINT64)(ULONG_PTR)nid->hWnd;
  g_tray_uid = nid->uID;
  g_tray_callback_msg = nid->uCallbackMessage;

  char logbuf[96];
  wsprintfA(
      logbuf,
      "write_tray_icon_file: wrote %dx%d icon, uid=%lu callback_msg=0x%lx",
      width, height, (unsigned long)g_tray_uid,
      (unsigned long)g_tray_callback_msg);
  debug_log(logbuf);
}

void post_tray_click(BOOL is_right_click) {
  char logbuf[128];

  if (!g_tray_hwnd) {
    return;
  }

  if (g_tray_icon_version_4) {
    POINT pt = {0, 0};
    GetCursorPos(&pt);
    WPARAM wp = MAKEWPARAM((WORD)pt.x, (WORD)pt.y);
    WORD notify_code = is_right_click ? WM_CONTEXTMENU : NIN_SELECT;
    LPARAM lp = MAKELPARAM(notify_code, (WORD)g_tray_uid);
    PostMessageW((HWND)(ULONG_PTR)g_tray_hwnd, g_tray_callback_msg, wp, lp);

    wsprintfA(logbuf,
              "post_tray_click: V4 format, x=%d y=%d notify=0x%x uid=%lu", pt.x,
              pt.y, notify_code, (unsigned long)g_tray_uid);
    debug_log(logbuf);
  } else {
    UINT msg = is_right_click ? WM_RBUTTONUP : WM_LBUTTONUP;
    PostMessageW((HWND)(ULONG_PTR)g_tray_hwnd, g_tray_callback_msg,
                 (WPARAM)g_tray_uid, (LPARAM)msg);

    wsprintfA(logbuf, "post_tray_click: legacy format, msg=0x%x uid=%lu",
              (unsigned int)msg, (unsigned long)g_tray_uid);
    debug_log(logbuf);
  }
}

static BOOL WINAPI fake_Shell_NotifyIconW(DWORD dwMessage,
                                          PNOTIFYICONDATAW nid) {
  char logbuf[128];
  wsprintfA(logbuf,
            "fake_Shell_NotifyIconW: dwMessage=%lu uVersion=%lu uFlags=0x%lx "
            "uid=%lu",
            (unsigned long)dwMessage, nid ? (unsigned long)nid->uVersion : 0,
            nid ? (unsigned long)nid->uFlags : 0,
            nid ? (unsigned long)nid->uID : 0);
  debug_log(logbuf);

  if (dwMessage == NIM_SETVERSION && nid) {
    InterlockedExchange((LONG volatile *)&g_tray_icon_version_4,
                        nid->uVersion >= NOTIFYICON_VERSION_4 ? 1 : 0);
  }

  if ((dwMessage == NIM_ADD || dwMessage == NIM_MODIFY) && nid) {
    write_tray_icon_file(nid);
  }

  return TRUE;
}

BOOL wp_tray_opts_passthrough(void) {
  WCHAR buf[32];
  if (GetEnvironmentVariableW(L"WALLPIPER_TRAY_OPTS", buf, 32) == 0) {
    return FALSE;
  }
  return lstrcmpiW(buf, L"passthrough") == 0;
}

void install_tray_hooks(void) {
  FARPROC origTray =
      patch_iat(GetModuleHandleW(NULL), "SHELL32.dll", "Shell_NotifyIconW",
                (FARPROC)(void *)fake_Shell_NotifyIconW);
  debug_log(
      origTray ? "install_progman_hook: patch_iat Shell_NotifyIconW OK"
               : "install_progman_hook: patch_iat Shell_NotifyIconW NOT FOUND");
}
