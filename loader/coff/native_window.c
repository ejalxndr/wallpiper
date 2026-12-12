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
 *
 * Native playback-condition forwarding for the KDE portal.
 *
 * Wallpaper Engine decides "pause when other application is
 * focused/maximized/fullscreen" from per-monitor bitmasks recomputed by an
 * internal detector from Win32 signals.  Those signals cannot see native
 * Plasma windows, PipeWire streams or Plasma's screensaver state.  We hook
 * the detector (resolved by signature scan, no fixed RVAs), let it run, then
 * OR the native values into the masks it just computed, before the playback
 * evaluator reads them.  The audio helper is hooked the same way, and the
 * sleep condition goes through WE's own sleep handler.  No new wallpiperctl
 * option is added: the user's existing
 * playbackfocus/playbackaudio/playbacksleep settings decide the action.
 *
 * The state file carries screen rects, not mask bits: capture channels follow
 * WE's swapchain creation order and are not stable across launches, while the
 * mask bits use WE's own monitor index.  We map each rect to a monitor index
 * with EnumDisplayMonitors in this process, the same enumeration WE uses.
 * The legacy 8-byte (channel-indexed) file is still accepted as a fallback.
 *
 * Every anchor is validated before patching; on ambiguity we fail closed
 * (that feature disabled) with a log message, so a future WE update degrades
 * to WE's native behaviour instead of corrupting state.
 */

#include "native_window.h"
#include "string.h"
#include "util.h"
#include "wallpiper/native_window_state.h"

/* cursor.c compiles the snare implementation into this DLL; here we only
 * reference the extern declarations. */
#define SNARE_STATIC
#include "libsnare.h"

/* --- wallpaper64.exe anchors (resolved by signature scan, not fixed RVA) ---
 *
 * Hardcoded RVAs/prologue bytes broke on every WE update.  We scan .text for
 * masked byte patterns and derive globals from RIP-relative instruction
 * operands, then validate semantics before patching.  On ambiguity/mismatch we
 * fail closed (feature disabled) with a log message.
 */

#define SYSTEM_FLAG_SCREEN_OFF 0x20u
#define INTERNAL_FLAG_WALLPAPERS_RESTORED 0x2u

typedef struct {
  const unsigned char *pat;
  const unsigned char *mask; /* 'x' = must match, '?' = wildcard */
  size_t len;
  const char *name;
} BytePattern;

/* Detector (window-state recompute) early-exit shape, starting at the
 * `xor r15d,r15d` after the prologue:
 *   xor r15d,r15d; mov rsi,rcx; cmp qword [rip+disp32],r15;
 *   mov qword [rcx+0x14],r15; je +n; mov dword [rcx+0x10],r15d;
 *   add rsp,imm8; pop r15; pop rsi; ret
 * The function entry is 8 bytes before this pattern (push rsi; push r15;
 * sub rsp,imm8), validated separately.  The dword at struct+0x10 is the
 * focus mask, +0x14 maximized, +0x18 fullscreen (see find_detector). */
static const unsigned char kDetectorPat[] = {
    0x45, 0x33, 0xff, 0x48, 0x8b, 0xf1, 0x4c, 0x39, 0x3d, 0, 0, 0, 0,
    0x4c, 0x89, 0x79, 0x14, 0x74, 0,    0x44, 0x89, 0x79, 0x10,
    0x48, 0x83, 0xc4, 0,             0x41, 0x5f, 0x5e, 0xc3};
static const unsigned char kDetectorMask[] =
    "xxxxxx" "xxx????" "xxxx" "x?" "xxxx" "xxx?" "xx" "x" "x";

/* Sleep handler: test dl,dl; je; mov eax,[rip+mode]; cmp eax,2; je;
 * cmp eax,4; jne; or dword [rip+flags],0x20; jmp; or dword [rip+flags],0x20;
 * jmp; and dword [rip+flags],~0x20; jmp; ret */
static const unsigned char kSleepHandlerPat[] = {
    0x84, 0xd2, 0x74, 0,    0x8b, 0x05, 0, 0,    0, 0,
    0x83, 0xf8, 0x02, 0x74, 0,    0x83, 0xf8, 0x04, 0x75, 0,
    0x83, 0x0d, 0, 0, 0, 0, 0x20, 0xe9, 0, 0,    0, 0,
    0x83, 0x0d, 0, 0, 0, 0, 0x20, 0xe9, 0, 0,    0, 0,
    0x83, 0x25, 0, 0, 0, 0, 0xdf, 0xe9, 0, 0,    0, 0, 0xc3};
static const unsigned char kSleepHandlerMask[] =
    "xx" "x?" "xx????" "xxx" "x?" "xxx" "x?" "xx????x" "x????"
    "xx????x" "x????" "xx????x" "x????" "x";

/* Playback-evaluator audio call site (inside the evaluator, after the
 * focus/maximized/fullscreen switches):
 *   cmp byte [rip+disp32],0; je; test sil,sil; je;
 *   lea rdx,[rip+disp32]; lea rcx,[rip+disp32]; call rel32; jmp;
 *   movzx eax,byte [rip+disp32]; test al,al
 * rcx is the audio object, its byte at +0x70 is the cached activity flag
 * the evaluator reads when it does not call the helper. */
static const unsigned char kAudioSitePat[] = {
    0x80, 0x3d, 0, 0, 0, 0, 0x00, 0x74, 0,    0x40, 0x84, 0xf6,
    0x74, 0,    0x48, 0x8d, 0x15, 0, 0, 0, 0, 0x48, 0x8d, 0x0d,
    0,    0,    0,    0,    0xe8, 0,    0,    0,    0,    0xeb,
    0,    0x0f, 0xb6, 0x05, 0,    0,    0,    0,    0x84, 0xc0};
static const unsigned char kAudioSiteMask[] =
    "xx????x" "x?" "xxx" "x?" "xxx????" "xxx????" "x????" "x?"
    "xxx????" "xx";

static const unsigned char kRestorePrologue[] = {
    0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0xba, 0x6f, 0x00, 0x00, 0x00};
static const unsigned char kRestorePrologueMask[] = "xxxxxxxxxxx";

/* Detector result-struct field offsets (validated in find_detector). */
#define DETECTOR_FOCUS_OFF 0x10u
#define DETECTOR_MAXIMIZED_OFF 0x14u
#define DETECTOR_FULLSCREEN_OFF 0x18u

typedef void(WINAPI *detect_callback_t)(void *state);
typedef unsigned long long(WINAPI *audio_detect_t)(void *audio_obj,
                                                     void *app_state);
typedef void(WINAPI *sleep_handler_t)(void *state, unsigned char active);
typedef void(WINAPI *wallpaper_restore_t)(void *hwnd);
typedef UINT_PTR(WINAPI *set_timer_t)(HWND, UINT_PTR, UINT, void *);

/*
 * WE only re-evaluates window state from its 0x68 WM_TIMER, whose interval is
 * the user setting `windowupdaterate` (clamped by WE to >=50 ms).  On this
 * setup that interval is ~1000 ms, which is what makes pausing feel delayed.
 * Clamp just that timer to 100 ms so the injected state is acted on promptly.
 */
#define WINDOW_UPDATE_TIMER_ID 0x68u
#define WINDOW_UPDATE_INTERVAL_MS 100u

static detect_callback_t real_detect_callback;
static audio_detect_t real_audio_detect;
static sleep_handler_t g_sleep_handler;
static wallpaper_restore_t g_wallpaper_restore;
static set_timer_t real_set_timer;
static snare_inline_t g_set_timer_hook;
static snare_inline_t g_audio_detect_hook;
static volatile unsigned int g_fullscreen_mask;
static volatile unsigned int g_maximized_mask;
static volatile unsigned int g_focus_mask;
static volatile unsigned int g_audio_active;
static volatile unsigned int g_screen_off;
static volatile unsigned int g_hook_calls;
static unsigned int *g_system_flags_addr;
static unsigned int *g_internal_flags_addr;
static unsigned char *g_audio_activity_addr;
static void *g_sleep_state;
static unsigned char *g_detector_struct;
static void *g_audio_obj;
static HWND g_main_hwnd;

/* Only the hook thread touches these transition guards. */
static unsigned int g_prev_audio_active;
static unsigned int g_prev_screen_off;

#define MAX_TRACKED_MONITORS 8u
static RECT g_monitor_rects[MAX_TRACKED_MONITORS];
static unsigned int g_monitor_count;
static unsigned int g_unmapped_screens;

/* Build "Z:<dir of cursor file>/wallpiper-native-window" from the cursor path
 * env var, so the state file follows WALLPIPER_TEMP_DIR like all other
 * wallpiper IPC files. */
static BOOL get_state_file_path(char *out, DWORD out_len) {
  char unix_path[MAX_PATH];
  DWORD len = GetEnvironmentVariableA("WALLPIPER_CURSOR_POS_FILE", unix_path,
                                      sizeof(unix_path));
  if (len == 0 || len >= sizeof(unix_path)) {
    return FALSE;
  }

  char *last_slash = NULL;
  for (char *p = unix_path; *p; ++p) {
    if (*p == '/') {
      last_slash = p;
    }
  }
  if (!last_slash) {
    return FALSE;
  }

  static const char name[] = "wallpiper-native-window";
  size_t dir_len = (size_t)(last_slash - unix_path);
  size_t needed =
      2 + dir_len + 1 + sizeof(name); /* "Z:" + dir + "/" + name + NUL */
  if (needed > (size_t)out_len) {
    return FALSE;
  }

  out[0] = 'Z';
  out[1] = ':';
  memcpy(out + 2, unix_path, dir_len);
  out[2 + dir_len] = '/';
  strcpy(out + 3 + dir_len, name);
  return TRUE;
}

static BOOL WINAPI monitor_enum_callback(HMONITOR monitor, HDC dc, RECT *rect,
                                         LPARAM data) {
  (void)monitor;
  (void)dc;
  (void)data;
  if (g_monitor_count < MAX_TRACKED_MONITORS) {
    g_monitor_rects[g_monitor_count++] = *rect;
  }
  return TRUE;
}

static void refresh_monitor_rects(void) {
  g_monitor_count = 0;
  EnumDisplayMonitors(NULL, NULL, monitor_enum_callback, 0);
}

/*
 * Translate the portal's native screen rects into WE's per-monitor bitmasks.
 * EnumDisplayMonitors order is the order WE itself uses for its monitor list;
 * capture channel order is not (it follows swapchain creation and varies per
 * launch).
 */
static void masks_from_state(const WpNativeWindowState *state,
                             unsigned int *fullscreenMask,
                             unsigned int *maximizedMask,
                             unsigned int *focusMask) {
  *fullscreenMask = 0;
  *maximizedMask = 0;
  *focusMask = 0;

  const int origin_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int origin_y = GetSystemMetrics(SM_YVIRTUALSCREEN);

  unsigned int i;
  for (i = 0; i < state->count && i < WP_NATIVE_WINDOW_STATE_MAX_SCREENS; ++i) {
    const WpNativeWindowScreen *screen = &state->screens[i];
    const int x = screen->x + origin_x;
    const int y = screen->y + origin_y;
    unsigned int j;
    for (j = 0; j < g_monitor_count; ++j) {
      const RECT *rect = &g_monitor_rects[j];
      if (x == rect->left && y == rect->top &&
          screen->width == rect->right - rect->left &&
          screen->height == rect->bottom - rect->top) {
        if (j < 32) {
          if (screen->flags & WP_NATIVE_WINDOW_FLAG_FULLSCREEN) {
            *fullscreenMask |= 1u << j;
          }
          if (screen->flags & WP_NATIVE_WINDOW_FLAG_MAXIMIZED) {
            *maximizedMask |= 1u << j;
          }
          if (screen->flags & WP_NATIVE_WINDOW_FLAG_FOCUSED) {
            *focusMask |= 1u << j;
          }
        }
        break;
      }
    }
    if (j == g_monitor_count) {
      ++g_unmapped_screens;
    }
  }
}

static DWORD WINAPI state_poll_thread(LPVOID param) {
  (void)param;

  char path[MAX_PATH + 4];
  if (!get_state_file_path(path, sizeof(path))) {
    debug_log("native_window: WALLPIPER_CURSOR_POS_FILE not set");
    return 0;
  }

  refresh_monitor_rects();
  char monitor_msg[96];
  wsprintfA(monitor_msg, "native_window: enumerated %u monitors",
            g_monitor_count);
  debug_log(monitor_msg);

  debug_log("native_window: state poll thread started");
  unsigned int log_ticks = 0;

  for (;;) {
    Sleep(100);

    HANDLE h =
        CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
      unsigned char payload[sizeof(WpNativeWindowState)];
      memset(payload, 0, sizeof(payload));
      DWORD read_bytes = 0;
      BOOL ok = ReadFile(h, payload, sizeof(payload), &read_bytes, NULL);
      CloseHandle(h);
      if (ok && read_bytes >= sizeof(unsigned int) * 2) {
        unsigned int magic = 0;
        if (read_bytes >= sizeof(unsigned int) * 3) {
          memcpy(&magic, payload + sizeof(unsigned int) * 2, sizeof(magic));
        }

        if (magic == WP_NATIVE_WINDOW_STATE_MAGIC &&
            read_bytes >= sizeof(WpNativeWindowState)) {
          WpNativeWindowState state;
          memcpy(&state, payload, sizeof(state));
          unsigned int fs = 0;
          unsigned int mx = 0;
          unsigned int focus = 0;
          masks_from_state(&state, &fs, &mx, &focus);
          g_fullscreen_mask = fs;
          g_maximized_mask = mx;
          g_focus_mask = focus;
          g_audio_active = state.audio_active ? 1u : 0u;
          g_screen_off = state.screen_off ? 1u : 0u;
        } else if (magic == WP_NATIVE_WINDOW_STATE_V1_MAGIC &&
                   read_bytes >= WP_NATIVE_WINDOW_STATE_V1_SIZE) {
          WpNativeWindowState state;
          memset(&state, 0, sizeof(state));
          memcpy(&state, payload, WP_NATIVE_WINDOW_STATE_V1_SIZE);
          unsigned int fs = 0;
          unsigned int mx = 0;
          unsigned int focus = 0;
          masks_from_state(&state, &fs, &mx, &focus);
          g_fullscreen_mask = fs;
          g_maximized_mask = mx;
          g_focus_mask = 0;
          g_audio_active = 0;
          g_screen_off = 0;
        } else {
          /* Legacy 8-byte, channel-indexed payload. */
          g_fullscreen_mask = ((const unsigned int *)payload)[0];
          g_maximized_mask = ((const unsigned int *)payload)[1];
          g_focus_mask = 0;
          g_audio_active = 0;
          g_screen_off = 0;
        }
      }
    }

    /* Every ~5 s, report that the hook is alive and which state it sees. */
    if (++log_ticks >= 50u) {
      log_ticks = 0;
      char msg[256];
      wsprintfA(msg,
                "native_window: hook_calls=%u monitors=%u unmapped=%u "
                "fs=%u mx=%u focus=%u audio=%u screen_off=%u hwnd=%p",
                g_hook_calls, g_monitor_count, g_unmapped_screens,
                g_fullscreen_mask, g_maximized_mask, g_focus_mask,
                g_audio_active, g_screen_off, (void *)g_main_hwnd);
      debug_log(msg);
    }
  }
}

/*
 * WE's playback evaluator reads the masks and globals immediately after the
 * hooked detector returns.  Injecting here means WE's own settings still
 * choose the action, and its own Win32 detections are preserved with OR.
 */
static void inject_native_playback_state(void *state) {
  /* The detector recomputes all three masks from scratch on every call, so
   * OR-ing the portal masks in here is not sticky: a cleared portal mask
   * disappears on the next tick, and WE's own Win32 detections survive. */
  if (g_detector_struct && state == (void *)g_detector_struct) {
    unsigned char *s = (unsigned char *)state;
    *(volatile unsigned int *)(s + DETECTOR_FOCUS_OFF) |= g_focus_mask;
    *(volatile unsigned int *)(s + DETECTOR_MAXIMIZED_OFF) |=
        g_maximized_mask;
    *(volatile unsigned int *)(s + DETECTOR_FULLSCREEN_OFF) |=
        g_fullscreen_mask;
  }

  unsigned int audio = g_audio_active;
  if (audio && g_audio_activity_addr) {
    *g_audio_activity_addr = 1;
  } else if (g_prev_audio_active && g_audio_activity_addr) {
    /* Only clear a transition we previously injected. */
    *g_audio_activity_addr = 0;
  }
  g_prev_audio_active = audio;

  unsigned int screen_off = g_screen_off;
  if (g_sleep_handler && screen_off != g_prev_screen_off) {
    unsigned int flags = g_system_flags_addr ? *g_system_flags_addr : 0;
    unsigned int has_flag = (flags & SYSTEM_FLAG_SCREEN_OFF) != 0;
    if (screen_off != has_flag) {
      /*
       * Call WE's own handler, not just its flag: with playbacksleep=stop the
       * handler is what destroys the wallpaper instances.  Its other argument
       * is the settings object the native callers pass at 0x1404e52e0.  The
       * flag check avoids applying the same transition twice if WE's native
       * power detection already ran.
       */
      g_sleep_handler(g_sleep_state, (unsigned char)screen_off);

      /*
       * On wake the native caller also restarts WE's wallpaper timers; the
       * sleep handler only clears the flag.  Skipping this leaves the
       * wallpapers destroyed/frozen even though WE is no longer "asleep".
       */
      if (!screen_off && g_wallpaper_restore && g_main_hwnd) {
        g_wallpaper_restore(g_main_hwnd);
      }

      if (g_internal_flags_addr) {
        if (screen_off) {
          *g_internal_flags_addr &= ~INTERNAL_FLAG_WALLPAPERS_RESTORED;
        } else {
          *g_internal_flags_addr |= INTERNAL_FLAG_WALLPAPERS_RESTORED;
        }
      }
    }
    g_prev_screen_off = screen_off;
  }
}

static void WINAPI fake_detect_callback(void *state) {
  if (real_detect_callback) {
    real_detect_callback(state);
  }

  g_hook_calls++;
  inject_native_playback_state(state);
}

/*
 * Preserve WE's own WASAPI detection (and its debounce/state machine), then
 * force the result (and the cached byte the evaluator reads on its
 * no-call path) when a native non-WE stream is active.
 */
static unsigned long long WINAPI fake_audio_detect(void *audio_obj,
                                                     void *app_state) {
  unsigned long long detected = 0;
  if (real_audio_detect) {
    detected = real_audio_detect(audio_obj, app_state);
  }
  if (g_audio_active) {
    if (audio_obj == g_audio_obj && g_audio_activity_addr) {
      *g_audio_activity_addr = 1;
    }
    return 1;
  }
  return detected;
}

static UINT_PTR WINAPI fake_set_timer(HWND hWnd, UINT_PTR nIDEvent,
                                      UINT uElapse, void *lpTimerFunc) {
  if (hWnd &&
      (nIDEvent == WINDOW_UPDATE_TIMER_ID || nIDEvent == 0x6cu ||
       nIDEvent == 0x6fu)) {
    /* WE's main window: needed to restart its timers on wake. */
    g_main_hwnd = hWnd;
  }
  if (nIDEvent == WINDOW_UPDATE_TIMER_ID &&
      uElapse > WINDOW_UPDATE_INTERVAL_MS) {
    uElapse = WINDOW_UPDATE_INTERVAL_MS;
  }
  return real_set_timer ? real_set_timer(hWnd, nIDEvent, uElapse, lpTimerFunc)
                        : 0;
}

static void install_window_update_timer_hook(void) {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (!user32) {
    user32 = LoadLibraryW(L"user32.dll");
  }
  if (!user32) {
    debug_log("native_window: could not resolve user32.dll for SetTimer");
    return;
  }

  void *target = (void *)GetProcAddress(user32, "SetTimer");
  if (!target) {
    debug_log("native_window: GetProcAddress(SetTimer) failed");
    return;
  }

  snare_inline_t hook = snare_inline_new(target, (void *)fake_set_timer);
  if (!hook) {
    debug_log("native_window: snare_inline_new(SetTimer) failed");
    return;
  }

  if (snare_inline_install(hook) != 0) {
    debug_log("native_window: snare_inline_install(SetTimer) failed");
    snare_inline_free(hook);
    return;
  }

  real_set_timer = (set_timer_t)snare_inline_get_trampoline(hook);
  if (!real_set_timer) {
    debug_log("native_window: no SetTimer trampoline, removing hook");
    snare_inline_remove(hook);
    snare_inline_free(hook);
    return;
  }

  g_set_timer_hook = hook;
  debug_log("native_window: clamped window update timer to 100 ms");
}

/* --- PE/signature resolver (fail closed) --- */

typedef struct {
  unsigned char *base;
  unsigned char *text;
  size_t text_size;
  unsigned char *data;
  size_t data_size;
  unsigned char *rdata;
  size_t rdata_size;
  DWORD image_size;
  DWORD timestamp;
} PeImage;

static BOOL pe_parse(HMODULE module, PeImage *out) {
  unsigned char *base = (unsigned char *)module;
  IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
  if (dos->e_magic != 0x5A4D) {
    return FALSE;
  }
  IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
  if (nt->Signature != 0x00004550 ||
      nt->OptionalHeader.Magic != 0x20b) {
    return FALSE;
  }
  out->base = base;
  out->image_size = nt->OptionalHeader.SizeOfImage;
  out->timestamp = nt->FileHeader.TimeDateStamp;
  out->text = out->data = out->rdata = NULL;
  out->text_size = out->data_size = out->rdata_size = 0;

  unsigned char *sec = (unsigned char *)nt + sizeof(IMAGE_NT_HEADERS64);
  for (unsigned int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
    unsigned char *s = sec + i * 40; /* IMAGE_SECTION_HEADER */
    char name[9];
    memcpy(name, s, 8);
    name[8] = 0;
    DWORD va = 0, vsz = 0;
    memcpy(&vsz, s + 8, 4);
    memcpy(&va, s + 12, 4);
    unsigned char *startp = base + va;
    size_t size = vsz;
    if (strcmp(name, ".text") == 0) {
      out->text = startp;
      out->text_size = size;
    } else if (strcmp(name, ".data") == 0) {
      out->data = startp;
      out->data_size = size;
    } else if (strcmp(name, ".rdata") == 0) {
      out->rdata = startp;
      out->rdata_size = size;
    }
  }
  return out->text && out->text_size;
}

static BOOL in_range(const void *p, unsigned char *start, size_t size) {
  const unsigned char *pc = (const unsigned char *)p;
  return pc >= start && pc < start + size;
}

static BOOL in_data(const PeImage *img, const void *p) {
  return in_range(p, img->data, img->data_size) ||
         in_range(p, img->rdata, img->rdata_size);
}

static BOOL pattern_match(const unsigned char *p, const BytePattern *bp) {
  for (size_t i = 0; i < bp->len; ++i) {
    if (bp->mask[i] == 'x' && p[i] != bp->pat[i]) {
      return FALSE;
    }
  }
  return TRUE;
}

static unsigned char *pattern_scan_unique(const PeImage *img,
                                          const BytePattern *bp) {
  unsigned char *found = NULL;
  if (!img->text || bp->len == 0 || bp->len > img->text_size) {
    return NULL;
  }
  for (size_t i = 0; i + bp->len <= img->text_size; ++i) {
    unsigned char *p = img->text + i;
    if (!pattern_match(p, bp)) {
      continue;
    }
    if (found) {
      char msg[160];
      wsprintfA(msg, "native_window: %s matched multiple locations, refusing",
                bp->name);
      debug_log(msg);
      return NULL;
    }
    found = p;
  }
  if (!found) {
    char msg[160];
    wsprintfA(msg, "native_window: %s not found", bp->name);
    debug_log(msg);
  }
  return found;
}

static unsigned char *rip_after(const unsigned char *insn, size_t insn_len,
                                size_t disp_off) {
  int disp = 0;
  memcpy(&disp, insn + disp_off, sizeof(disp));
  return (unsigned char *)insn + insn_len + disp;
}

static BOOL in_data_span(const PeImage *img, const void *p, size_t len) {
  return len > 0 && in_data(img, p) &&
         in_data(img, (const unsigned char *)p + len - 1);
}

static BOOL in_text(const PeImage *img, const void *p) {
  return in_range(p, img->text, img->text_size);
}

static BOOL contains_seq(const unsigned char *start, size_t len,
                         const unsigned char *seq, size_t seq_len) {
  if (seq_len == 0 || seq_len > len) {
    return FALSE;
  }
  for (size_t i = 0; i + seq_len <= len; ++i) {
    if (memcmp(start + i, seq, seq_len) == 0) {
      return TRUE;
    }
  }
  return FALSE;
}

static BOOL has_or_disp8(const unsigned char *start, size_t len,
                         unsigned char disp) {
  if (len < 3) {
    return FALSE;
  }
  for (size_t i = 0; i + 2 < len; ++i) {
    if (start[i] == 0x09 && (start[i + 1] & 0xc0) == 0x40 &&
        start[i + 2] == disp) {
      return TRUE;
    }
    if (start[i] == 0x41 && i + 3 < len && start[i + 1] == 0x09 &&
        (start[i + 2] & 0xc0) == 0x40 && start[i + 3] == disp) {
      return TRUE;
    }
  }
  return FALSE;
}

/* Record direct E8 callers of fn (up to 8 sites); return total count. */
static unsigned int find_e8_callers(const PeImage *img,
                                    const unsigned char *fn,
                                    unsigned char **sites,
                                    unsigned int max_sites) {
  unsigned int count = 0;
  for (size_t i = 0; i + 5 <= img->text_size; ++i) {
    unsigned char *p = img->text + i;
    if (p[0] != 0xE8) {
      continue;
    }
    if (rip_after(p, 5, 1) != fn) {
      continue;
    }
    if (count < max_sites) {
      sites[count] = p;
    }
    ++count;
  }
  return count;
}

static unsigned char *find_sleep_handler(const PeImage *img,
                                         unsigned int **out_system_flags,
                                         unsigned int **out_mode,
                                         void **out_sleep_state,
                                         unsigned int **out_internal_flags) {
  BytePattern bp = {kSleepHandlerPat, kSleepHandlerMask,
                    sizeof(kSleepHandlerPat), "sleep handler"};
  unsigned char *fn = pattern_scan_unique(img, &bp);
  if (!fn) {
    return NULL;
  }
  if (fn > img->text && fn[-1] != 0xcc) {
    debug_log("native_window: sleep handler not at padding boundary");
    return NULL;
  }

  /* mode = mov eax,[rip+disp32] operand; flags = the or/and 0x20 operands.
   * All three flag operands (or/or/and) must agree. */
  unsigned char *mode = rip_after(fn + 4, 6, 2);
  unsigned char *flags = rip_after(fn + 20, 7, 2);
  if (rip_after(fn + 32, 7, 2) != flags || rip_after(fn + 44, 7, 2) != flags ||
      mode == flags || !in_data_span(img, mode, 4) ||
      !in_data_span(img, flags, 4)) {
    debug_log("native_window: sleep handler mode/flags operands invalid");
    return NULL;
  }
  *out_system_flags = (unsigned int *)flags;
  *out_mode = (unsigned int *)mode;

  unsigned char *sites[8];
  unsigned int ncallers = find_e8_callers(img, fn, sites, 8);
  if (ncallers == 0) {
    debug_log("native_window: sleep handler has no callers");
    return NULL;
  }

  /* State arg: lea rcx,[rip+disp32] before a call site, consistent across
   * sites where found. */
  *out_sleep_state = NULL;
  for (unsigned int s = 0; s < ncallers && s < 8; ++s) {
    unsigned char *p = sites[s];
    for (size_t back = 3; back < 80 && (p - back) >= img->text; ++back) {
      unsigned char *q = p - back;
      if (q[0] == 0x48 && q[1] == 0x8d && q[2] == 0x0d) {
        unsigned char *st = rip_after(q, 7, 3);
        if (in_data(img, st)) {
          if (*out_sleep_state && *out_sleep_state != (void *)st) {
            debug_log("native_window: sleep state arg inconsistent");
            return NULL;
          }
          *out_sleep_state = (void *)st;
          break;
        }
      }
    }
  }
  if (!*out_sleep_state) {
    debug_log("native_window: sleep handler state arg not recovered");
    return NULL;
  }

  /* Internal flags: after a call site WE does
   *   mov edx,[rip+X]; and/or edx,<bit1 flips>; mov [rip+X],edx
   * (clear bit 1 on sleep, set it on wake).  Accept only a target that is
   * consistent across every call site that yields one. */
  *out_internal_flags = NULL;
  static const unsigned char kOrEdx2[] = {0x83, 0xca, 0x02};
  static const unsigned char kAndEdxM3[] = {0x83, 0xe2, 0xfd};
  static const unsigned char kAndEdxM3Long[] = {0x81, 0xe2, 0xfd, 0xff, 0xff, 0xff};
  for (unsigned int s = 0; s < ncallers && s < 8; ++s) {
    unsigned char *p = sites[s] + 5;
    size_t window = 0x30;
    if (p + window > img->text + img->text_size) {
      window = (size_t)(img->text + img->text_size - p);
    }
    for (size_t j = 0; j + 6 <= window; ++j) {
      unsigned char *q = p + j;
      if (q[0] != 0x8b || q[1] != 0x15) {
        continue;
      }
      unsigned char *x = rip_after(q, 6, 2);
      if (!in_data_span(img, x, 4)) {
        continue;
      }
      for (size_t k = j + 6; k + 6 <= window; ++k) {
        unsigned char *r = p + k;
        if (r[0] != 0x89 || r[1] != 0x15 || rip_after(r, 6, 2) != x) {
          continue;
        }
        size_t mid_len = k - (j + 6);
        if (contains_seq(p + j + 6, mid_len, kOrEdx2, sizeof(kOrEdx2)) ||
            contains_seq(p + j + 6, mid_len, kAndEdxM3, sizeof(kAndEdxM3)) ||
            contains_seq(p + j + 6, mid_len, kAndEdxM3Long,
                         sizeof(kAndEdxM3Long))) {
          if (*out_internal_flags &&
              *out_internal_flags != (unsigned int *)x) {
            debug_log("native_window: internal flags target inconsistent");
            *out_internal_flags = NULL;
            return fn;
          }
          *out_internal_flags = (unsigned int *)x;
        }
        break;
      }
    }
  }
  return fn;
}

static unsigned char *find_restore(const PeImage *img) {
  BytePattern bp = {kRestorePrologue, kRestorePrologueMask,
                    sizeof(kRestorePrologue), "wallpaper restore"};
  unsigned char *fn = pattern_scan_unique(img, &bp);
  if (!fn) {
    return NULL;
  }
  /* Restarting timers 0x6f and 0x6c via IAT KillTimer/SetTimer calls. */
  static const unsigned char kMovEdx6c[] = {0xba, 0x6c, 0x00, 0x00, 0x00};
  size_t window = 0x60;
  if (fn + window > img->text + img->text_size) {
    window = (size_t)(img->text + img->text_size - fn);
  }
  if (!contains_seq(fn, window, kMovEdx6c, sizeof(kMovEdx6c))) {
    debug_log("native_window: restore missing timer 0x6c restart");
    return NULL;
  }
  return fn;
}

/*
 * Detector: recompute window state into a result struct passed in rcx.
 * Validated by (a) the early-exit shape above, (b) a dword store to
 * struct+0x10 in the body, (c) an EnumWindows walk whose callback ORs
 * bits into struct+0x14 and struct+0x18, and (d) exactly one direct
 * caller (the playback evaluator) which passes a fixed .data struct and
 * then reads struct+0x10/+0x14/+0x18 back.  Mask roles: the evaluator's
 * focus switch is gated on +0x10, maximized uses +0x14, fullscreen
 * +0x18.
 */
static unsigned char *find_detector(const PeImage *img,
                                    unsigned char **out_struct_base,
                                    unsigned char **out_eval_call_site) {
  BytePattern bp = {kDetectorPat, kDetectorMask, sizeof(kDetectorPat),
                    "detector"};
  unsigned char *hit = pattern_scan_unique(img, &bp);
  if (!hit) {
    return NULL;
  }
  unsigned char *fn = hit - 8;
  static const unsigned char kPrologue[] = {0x40, 0x56, 0x41, 0x57,
                                            0x48, 0x83, 0xec};
  if (fn < img->text || memcmp(fn, kPrologue, sizeof(kPrologue)) != 0) {
    debug_log("native_window: detector prologue mismatch");
    return NULL;
  }
  unsigned char *disable_flag = rip_after(hit + 6, 7, 3);
  if (!in_data_span(img, disable_flag, 8)) {
    debug_log("native_window: detector disable-flag ref not in data");
    return NULL;
  }

  size_t body_len = 0x600;
  if (fn + body_len > img->text + img->text_size) {
    body_len = (size_t)(img->text + img->text_size - fn);
  }
  static const unsigned char kStoreFocus[] = {0x89, 0x46, 0x10};
  if (!contains_seq(fn, body_len, kStoreFocus, sizeof(kStoreFocus))) {
    debug_log("native_window: detector focus-mask store not found");
    return NULL;
  }

  /* EnumWindows(callback, &global): lea rdx,[rip]; lea rcx,[rip]; call [rip] */
  unsigned char *callback = NULL;
  unsigned int enum_matches = 0;
  for (size_t i = 0; i + 16 <= body_len; ++i) {
    unsigned char *p = fn + i;
    if (p[0] == 0x48 && p[1] == 0x8d && p[2] == 0x15 &&
        p[7] == 0x48 && p[8] == 0x8d && p[9] == 0x0d &&
        p[14] == 0xff && p[15] == 0x15) {
      callback = rip_after(p + 7, 7, 3);
      ++enum_matches;
    }
  }
  if (enum_matches != 1 || !callback || !in_text(img, callback)) {
    debug_log("native_window: detector EnumWindows walk unresolved");
    return NULL;
  }
  size_t cb_len = 0x800;
  if (callback + cb_len > img->text + img->text_size) {
    cb_len = (size_t)(img->text + img->text_size - callback);
  }
  if (!has_or_disp8(callback, cb_len, (unsigned char)DETECTOR_MAXIMIZED_OFF) ||
      !has_or_disp8(callback, cb_len, (unsigned char)DETECTOR_FULLSCREEN_OFF)) {
    debug_log("native_window: detector callback mask stores not found");
    return NULL;
  }

  unsigned char *sites[8];
  unsigned int ncallers = find_e8_callers(img, fn, sites, 8);
  if (ncallers != 1) {
    char msg[128];
    wsprintfA(msg, "native_window: detector callers=%u, refusing", ncallers);
    debug_log(msg);
    return NULL;
  }
  unsigned char *call_site = sites[0];

  /* Result struct: lea rcx,[rip+disp32] just before the call. */
  unsigned char *struct_base = NULL;
  for (size_t back = 7; back <= 0x20; back += 1) {
    unsigned char *q = call_site - back;
    if (q < img->text) {
      break;
    }
    if (q[0] == 0x48 && q[1] == 0x8d && q[2] == 0x0d) {
      unsigned char *cand = rip_after(q, 7, 3);
      if (in_data_span(img, cand, 0x20)) {
        struct_base = cand;
        break;
      }
    }
  }
  if (!struct_base) {
    debug_log("native_window: detector struct arg not recovered");
    return NULL;
  }

  /* Evaluator must read all three mask fields right after the call. */
  BOOL seen_focus = FALSE, seen_max = FALSE, seen_full = FALSE;
  size_t win = 0x300;
  if (call_site + win > img->text + img->text_size) {
    win = (size_t)(img->text + img->text_size - call_site);
  }
  for (size_t i = 0; i + 7 <= win; ++i) {
    unsigned char *p = call_site + i;
    size_t pre = 0;
    if ((p[0] == 0x8b || p[0] == 0x89) && (p[1] & 0xc7) == 0x05) {
      pre = 2;
    } else if ((p[0] == 0x44 || p[0] == 0x45) && p[1] == 0x8b &&
               (p[2] & 0xc7) == 0x05) {
      pre = 3;
    }
    if (!pre) {
      continue;
    }
    unsigned char *t = rip_after(p, pre + 4, pre);
    if (t == struct_base + DETECTOR_FOCUS_OFF) {
      seen_focus = TRUE;
    } else if (t == struct_base + DETECTOR_MAXIMIZED_OFF) {
      seen_max = TRUE;
    } else if (t == struct_base + DETECTOR_FULLSCREEN_OFF) {
      seen_full = TRUE;
    }
  }
  if (!seen_focus || !seen_max || !seen_full) {
    debug_log("native_window: evaluator mask-field reads not found");
    return NULL;
  }

  *out_struct_base = struct_base;
  *out_eval_call_site = call_site;
  return fn;
}

/*
 * Audio helper, derived from its sole call site in the evaluator (see
 * kAudioSitePat).  The helper enumerates WASAPI sessions itself; we hook
 * its byte result and its cached-activity byte at audio_obj+0x70.
 */
static unsigned char *find_audio_detect(const PeImage *img,
                                        unsigned char *eval_call_site,
                                        void **out_audio_obj,
                                        unsigned char **out_cache_byte) {
  BytePattern bp = {kAudioSitePat, kAudioSiteMask, sizeof(kAudioSitePat),
                    "audio call site"};
  unsigned char *site = pattern_scan_unique(img, &bp);
  if (!site) {
    return NULL;
  }
  if (!eval_call_site || site <= eval_call_site ||
      site > eval_call_site + 0x600) {
    debug_log("native_window: audio call site outside evaluator window");
    return NULL;
  }
  unsigned char *cmp_obj = rip_after(site, 7, 2);
  unsigned char *param2_obj = rip_after(site + 14, 7, 3);
  unsigned char *audio_obj = rip_after(site + 21, 7, 3);
  unsigned char *fn = rip_after(site + 28, 5, 1);
  unsigned char *cache_byte = rip_after(site + 35, 7, 3);
  if (cmp_obj != audio_obj || cache_byte != audio_obj + 0x70 ||
      !in_data_span(img, audio_obj, 0x71) || !in_data(img, param2_obj) ||
      !in_text(img, fn)) {
    debug_log("native_window: audio call-site operands invalid");
    return NULL;
  }
  size_t body_len = 0x900;
  if (fn + body_len > img->text + img->text_size) {
    body_len = (size_t)(img->text + img->text_size - fn);
  }
  static const unsigned char kStoreCache[] = {0xc6, 0x46, 0x70, 0x00};
  static const unsigned char kStoreCacheReg[] = {0x88, 0x7e, 0x70};
  if (!contains_seq(fn, body_len, kStoreCache, sizeof(kStoreCache)) &&
      !contains_seq(fn, body_len, kStoreCacheReg, sizeof(kStoreCacheReg))) {
    debug_log("native_window: audio helper cache store not found");
    return NULL;
  }
  *out_audio_obj = (void *)audio_obj;
  *out_cache_byte = cache_byte;
  return fn;
}


static void install_audio_detect_hook_resolved(unsigned char *fn) {
  snare_inline_t hook = snare_inline_new(fn, (void *)fake_audio_detect);
  if (!hook) {
    debug_log("native_window: snare_inline_new failed for audio detector");
    return;
  }
  if (snare_inline_install(hook) != 0) {
    debug_log("native_window: could not install audio detector hook");
    snare_inline_free(hook);
    return;
  }
  real_audio_detect = (audio_detect_t)snare_inline_get_trampoline(hook);
  if (!real_audio_detect) {
    debug_log("native_window: no audio detector trampoline, removing hook");
    snare_inline_remove(hook);
    snare_inline_free(hook);
    return;
  }
  g_audio_detect_hook = hook;
  char msg[128];
  wsprintfA(msg, "native_window: hooked audio detector at %p", (void *)fn);
  debug_log(msg);
}

void install_native_window_hook(void) {
  if (!running_as_wallpaper64()) {
    return;
  }

  HMODULE base = GetModuleHandleW(NULL);
  if (!base) {
    debug_log("native_window: no main module");
    return;
  }

  PeImage img;
  memset(&img, 0, sizeof(img));
  if (!pe_parse(base, &img)) {
    debug_log("native_window: PE parse failed; native conditions disabled");
    return;
  }
  {
    char msg[192];
    wsprintfA(msg,
              "native_window: image base=%p size=0x%x ts=0x%08x text=%p+0x%x data=%p+0x%x",
              (void *)img.base, (unsigned)img.image_size, (unsigned)img.timestamp,
              (void *)img.text, (unsigned)img.text_size,
              (void *)img.data, (unsigned)img.data_size);
    debug_log(msg);
  }

  unsigned char *detector_struct = NULL;
  unsigned char *eval_call_site = NULL;
  unsigned char *fn = find_detector(&img, &detector_struct, &eval_call_site);
  if (!fn) {
    debug_log("native_window: detector unresolved; native "
              "focus/fullscreen/maximized injection disabled");
    return;
  }
  g_detector_struct = detector_struct;

  /* Derive sleep handler + system flags (fail closed per feature). */
  unsigned int *system_flags = NULL;
  unsigned int *sleep_mode = NULL;
  unsigned int *internal_flags = NULL;
  void *sleep_state = NULL;
  unsigned char *sleep_fn = find_sleep_handler(
      &img, &system_flags, &sleep_mode, &sleep_state, &internal_flags);
  if (sleep_fn && system_flags && sleep_state) {
    g_system_flags_addr = system_flags;
    g_internal_flags_addr = internal_flags;
    g_sleep_state = sleep_state;
    g_sleep_handler = (sleep_handler_t)(void *)sleep_fn;
    {
      char msg[256];
      wsprintfA(msg,
                "native_window: resolved sleep handler at %p (sys=%p "
                "mode=%p internal=%p state=%p)",
                (void *)sleep_fn, (void *)system_flags, (void *)sleep_mode,
                (void *)internal_flags, sleep_state);
      debug_log(msg);
    }
  } else {
    debug_log("native_window: sleep handler unresolved; playbacksleep "
              "condition disabled");
  }

  unsigned char *restore_fn = find_restore(&img);
  if (restore_fn) {
    g_wallpaper_restore = (wallpaper_restore_t)(void *)restore_fn;
    debug_log("native_window: resolved wallpaper restore");
  } else {
    debug_log("native_window: wallpaper restore unresolved; wallpapers may "
              "stay frozen after wake");
  }

  snare_inline_t hook = snare_inline_new(fn, (void *)fake_detect_callback);
  if (!hook) {
    debug_log("native_window: snare_inline_new failed for detector");
    return;
  }
  if (snare_inline_install(hook) != 0) {
    debug_log("native_window: snare_inline_install failed for detector");
    snare_inline_free(hook);
    return;
  }
  real_detect_callback = (detect_callback_t)snare_inline_get_trampoline(hook);
  if (!real_detect_callback) {
    debug_log("native_window: no detector trampoline, removing hook");
    snare_inline_remove(hook);
    snare_inline_free(hook);
    return;
  }

  {
    char msg[256];
    wsprintfA(msg,
              "native_window: hooked detector at %p (struct=%p sys=%p)",
              (void *)fn, (void *)detector_struct,
              (void *)g_system_flags_addr);
    debug_log(msg);
  }

  /* Audio: hook the helper derived from its evaluator call site. */
  {
    void *audio_obj = NULL;
    unsigned char *audio_cache = NULL;
    unsigned char *audio_fn = find_audio_detect(&img, eval_call_site,
                                                &audio_obj, &audio_cache);
    if (audio_fn) {
      g_audio_obj = audio_obj;
      g_audio_activity_addr = audio_cache;
      install_audio_detect_hook_resolved(audio_fn);
    } else {
      debug_log("native_window: audio detector unresolved; playbackaudio "
                "condition disabled");
    }
  }

  install_window_update_timer_hook();

  HANDLE thread = CreateThread(NULL, 0, state_poll_thread, NULL, 0, NULL);
  if (thread) {
    CloseHandle(thread);
  } else {
    debug_log("native_window: failed to start state poll thread");
  }
}
