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
 * focused/maximized/fullscreen" from per-monitor bitmasks inside
 * wallpaper64.exe, plus an audio-activity byte and a screen-off system flag.
 * Those values are recomputed from Win32 signals inside WE's playback
 * evaluator's detector, which cannot see native Plasma windows, PipeWire
 * streams or Plasma's screensaver state.  We hook that detector, let it run,
 * then OR/inject the native values before the evaluator reads them.  No new
 * wallpiperctl option is added: the user's existing
 * playbackfocus/playbackaudio/playbacksleep settings decide the action.
 *
 * Nothing about WE's layout is hardcoded.  At startup we discover it from the
 * running PE image using semantic anchors:
 *
 *   1. Find the playback* config strings in the image, then the RIP-relative
 *      LEA references to them in executable code, then the nearby
 *      RIP-relative store that saves each parsed setting to a global.
 *   2. Find the evaluator: the code cluster that reads those setting globals.
 *   3. Find its detector: the function called by the evaluator that calls
 *      user32!GetForegroundWindow / user32!EnumWindows through the IAT (resolved
 *      via GetProcAddress at runtime, so no import RVAs are hardcoded either).
 *   4. Derive the state struct pointer from the LEA RCX immediately preceding
 *      that call, then the three consecutive DWORD mask globals read by the
 *      evaluator inside that struct and written by the detector (focus,
 *      maximized, fullscreen, in ascending order).
 *   5. Derive the system-flags DWORD from the bit-5 (0x20) shift/test in the
 *      evaluator near the state struct, and the audio-activity byte from the
 *      byte comparison in the evaluator that is also cleared with MOV BYTE.
 *   6. Find the per-window record table: the evaluator head loads its base and
 *      end pointers with two adjacent REX.W RIP-relative qword loads whose
 *      targets are 8 bytes apart, feeding the stride-0x28 record loop gated on
 *      the type DWORD at +0x24 (4 = window record).  Used by the record-focus
 *      repair pass below.
 *
 * Every step fails closed: if an anchor is not found, that feature's address
 * stays NULL and injection for it is skipped.  If the detector cannot be
 * identified or hooked, no injection happens at all.
 *
 * The file carries screen rects, not mask bits: capture channels follow WE's
 * swapchain creation order and are not stable across launches, while the mask
 * bits use WE's own monitor index.  We map each rect to a monitor index with
 * EnumDisplayMonitors in this process, the same enumeration WE uses.  The
 * legacy 8-byte (channel-indexed) file is still accepted as a fallback.
 */

#include "native_window.h"
#include "pe_iat.h"
#include "string.h"
#include "util.h"
#include "wallpiper/native_window_state.h"

/* cursor.c compiles the snare implementation into this DLL; here we only
 * reference the extern declarations. */
#define SNARE_STATIC
#include "libsnare.h"

#define SYSTEM_FLAG_SCREEN_OFF 0x20u

typedef void(WINAPI *detect_callback_t)(void *state);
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
static set_timer_t real_set_timer;
static snare_inline_t g_set_timer_hook;
static volatile unsigned int g_fullscreen_mask;
static volatile unsigned int g_maximized_mask;
static volatile unsigned int g_focus_mask;
static volatile unsigned int g_audio_active;
static volatile unsigned int g_screen_off;
static volatile unsigned int g_hook_calls;
static unsigned int *g_fullscreen_addr;
static unsigned int *g_maximized_addr;
static unsigned int *g_focus_addr;
static unsigned int *g_system_flags_addr;
static unsigned char *g_audio_gate_addr;
static unsigned char *g_audio_cached_addr;
/* The last-applied play byte the record-apply change gate compares against
 * (see nw_discover_record_apply); 0 when undiscovered → trigger off. */
static int *g_last_record_addr;
/*
 * One-shot: the relay's topology publish sets it when the relay's monitor
 * count increases (a monitor came back after a hot-unplug, or a physical
 * monitor with no state record was seeded into the relay); the detector hook
 * consumes it and poisons the last-applied dword so the evaluator's change
 * gate re-applies the record and WE's monitor-removal pause is released.
 */
static volatile unsigned int g_reapply_needed;

typedef unsigned long long(WINAPI *audio_detect_t)(void *obj, void *app);
static audio_detect_t real_audio_detect;
static snare_inline_t g_audio_detect_hook;

/* Only the hook thread touches these transition guards. */
static unsigned int g_prev_audio_active;
static unsigned int g_prev_screen_off;

#define MAX_TRACKED_MONITORS 8u
static RECT g_monitor_rects[MAX_TRACKED_MONITORS];
static unsigned int g_monitor_count;
static unsigned int g_unmapped_screens;
/*
 * Diagnostic: bitmask of Wine monitors that no state screen landed on, i.e.
 * screens the portal no longer sees (hot-unplugged).  Set by masks_from_state
 * and only read for logging.
 */
static unsigned int g_dead_monitors;
/*
 * Diagnostic: bits the repair pass OR'd into the focus mask on the last
 * injection — dead monitors the >=50%-overlap fallback had hidden from the
 * dead-monitor check.  Written by the hook thread, only read for logging.
 */
static volatile unsigned int g_repair_mask;
/*
 * Diagnostic: bits the record-table pass OR'd — window records whose monitor
 * index no longer names a live, exactly-matched Wine monitor (orphaned by a
 * hot-unplug that shrank or re-based the monitor list).  A subset of
 * g_repair_mask.  Written by the hook thread, only read for logging.
 */
static volatile unsigned int g_record_repair;
/*
 * Diagnostic: bits of the *powered-off* screen's Wine monitors — matched
 * monitors whose matched state screen is not the focus screen while the global
 * screen_off flag is set.  The detector-hook pass clears their audio bit from
 * the shared focus+audio dword and folds them into the dead set so the focus
 * gate mutes them.  Written by the hook thread, only read for logging.
 */
static volatile unsigned int g_screen_off_monitors;
/*
 * Diagnostic: the HMONITOR of each entry in g_monitor_rects, from the same
 * EnumDisplayMonitors pass.  The record table's +0x10 qword is believed to be
 * the record's HMONITOR; the one-shot table dump logs it so that assumption
 * stays cross-checkable against this list.  Poll thread only.
 */
static ULONG_PTR g_monitor_handles[MAX_TRACKED_MONITORS];
/* Topology snapshot for change detection; only the poll thread touches it. */
static RECT g_snapshot_rects[MAX_TRACKED_MONITORS];
static unsigned int g_snapshot_count;
static BOOL g_snapshot_valid;

/*
 * Origin of the KScreen→Wine offset: the min edge of the enumerated physical
 * monitor rects.  Derived from the rects themselves rather than from
 * GetSystemMetrics(SM_[XY]VIRTUALSCREEN): the display relay hooks that query
 * too, and once the relay is active a hooked read would return the relay's
 * own origin (the min edge of the published topology) instead of the
 * physical Wine origin — and every state screen would translate into empty
 * space.  Poll thread only; g_monitor_rects is written by the same thread.
 */
static void physical_origin(int *out_x, int *out_y) {
  if (g_monitor_count == 0) {
    *out_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    *out_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    return;
  }
  int ox = g_monitor_rects[0].left;
  int oy = g_monitor_rects[0].top;
  for (unsigned int i = 1; i < g_monitor_count; ++i) {
    if (g_monitor_rects[i].left < ox) ox = g_monitor_rects[i].left;
    if (g_monitor_rects[i].top < oy) oy = g_monitor_rects[i].top;
  }
  *out_x = ox;
  *out_y = oy;
}

/*
 * Generic Win32 display-topology relay.
 *
 * Desktop compositors that do not drive the Win32 display stack directly
 * (e.g. XRandR changes forwarded by a compatibility layer) update the
 * screen layout, but a long-running Win32 app can keep stale cached
 * EnumDisplayMonitors / GetMonitorInfoW / GetSystemMetrics data and miss
 * WM_DISPLAYCHANGE.  The relay keeps those standard Win32 queries in sync
 * with the screen monitor list — the portal state file's bound screens plus
 * any physical monitor they do not cover — and broadcasts the regular
 * Windows display-change notifications, so the app re-enumerates its
 * monitor list exactly as it does after a Windows display change — no
 * phantom screens and no process restart.
 *
 * When no relay topology has been published, every hook passes straight
 * through to the real Win32 implementation (zero behaviour change on a
 * normal Windows desktop).
 */
#define NW_MAX_RELAY_DEVICES 8u

typedef struct {
  RECT monitor;
  RECT work;
  DWORD flags;
  WCHAR device[CCHDEVICENAME];
} nw_relay_monitor;

typedef struct {
  nw_relay_monitor monitors[NW_MAX_RELAY_DEVICES];
  unsigned int count;
  int origin_x;
  int origin_y;
  int virtual_w;
  int virtual_h;
  BOOL active;
} nw_relay_topology;

/* Written by the poll thread, read by the query hooks on any thread. */
static nw_relay_topology g_relay_topo;

static BOOL (WINAPI *real_EnumDisplayMonitors)(
    HDC, const RECT *, BOOL(WINAPI *)(HMONITOR, HDC, RECT *, LPARAM), LPARAM);
static BOOL (WINAPI *real_GetMonitorInfoW)(HMONITOR, MONITORINFO *);
static BOOL (WINAPI *real_EnumDisplayDevicesW)(LPCWSTR, DWORD,
                                               DISPLAY_DEVICEW *, DWORD);
static int (WINAPI *real_GetSystemMetrics)(int);

static HMONITOR nw_relay_handle(unsigned int index) {
  return (HMONITOR)(ULONG_PTR)(0x80000000u | (index + 1u));
}

static BOOL nw_relay_index(HMONITOR monitor, unsigned int *out) {
  ULONG_PTR h = (ULONG_PTR)monitor;
  if ((h & 0x80000000u) == 0) {
    return FALSE;
  }
  unsigned int idx = (unsigned int)(h & 0x7FFFFFFFu) - 1u;
  if (idx >= g_relay_topo.count) {
    return FALSE;
  }
  *out = idx;
  return TRUE;
}

static BOOL nw_relay_rect_intersects(const RECT *a, const RECT *b) {
  return a->left < b->right && b->left < a->right && a->top < b->bottom &&
         b->top < a->bottom;
}

static BOOL WINAPI fake_EnumDisplayMonitors(
    HDC hdc, const RECT *clip,
    BOOL(WINAPI *callback)(HMONITOR, HDC, RECT *, LPARAM), LPARAM data) {
  if (!g_relay_topo.active || !callback) {
    return real_EnumDisplayMonitors
               ? real_EnumDisplayMonitors(hdc, clip, callback, data)
               : FALSE;
  }
  BOOL ok = TRUE;
  for (unsigned int i = 0; i < g_relay_topo.count; ++i) {
    RECT r = g_relay_topo.monitors[i].monitor;
    if (clip && !nw_relay_rect_intersects(clip, &r)) {
      continue;
    }
    if (!callback(nw_relay_handle(i), hdc, &r, data)) {
      ok = FALSE;
      break;
    }
  }
  return ok;
}

static BOOL WINAPI fake_GetMonitorInfoW(HMONITOR monitor, MONITORINFO *info) {
  unsigned int idx;
  if (g_relay_topo.active && info && nw_relay_index(monitor, &idx)) {
    const nw_relay_monitor *m = &g_relay_topo.monitors[idx];
    DWORD cb = info->cbSize;
    memset(info, 0, cb <= sizeof(MONITORINFOEXW) ? cb : sizeof(MONITORINFOEXW));
    info->cbSize = cb;
    info->rcMonitor = m->monitor;
    info->rcWork = m->work;
    info->dwFlags = m->flags;
    if (cb >= sizeof(MONITORINFOEXW)) {
      memcpy(((MONITORINFOEXW *)info)->szDevice, m->device,
             sizeof(m->device));
    }
    return TRUE;
  }
  return real_GetMonitorInfoW ? real_GetMonitorInfoW(monitor, info) : FALSE;
}

static BOOL WINAPI fake_EnumDisplayDevicesW(LPCWSTR device, DWORD index,
                                            DISPLAY_DEVICEW *out, DWORD flags) {
  if (g_relay_topo.active && (!device || device[0] == 0)) {
    if (index >= g_relay_topo.count) {
      return FALSE;
    }
    if (!out || out->cb < sizeof(DISPLAY_DEVICEW)) {
      return FALSE;
    }
    const nw_relay_monitor *m = &g_relay_topo.monitors[index];
    memset(out, 0, sizeof(DISPLAY_DEVICEW));
    out->cb = sizeof(DISPLAY_DEVICEW);
    memcpy(out->DeviceName, m->device, sizeof(m->device));
    out->StateFlags = DISPLAY_DEVICE_ACTIVE | m->flags;
    return TRUE;
  }
  return real_EnumDisplayDevicesW
             ? real_EnumDisplayDevicesW(device, index, out, flags)
             : FALSE;
}

static int WINAPI fake_GetSystemMetrics(int index) {
  if (g_relay_topo.active) {
    switch (index) {
      case SM_CXSCREEN:
      case SM_CXVIRTUALSCREEN:
        return g_relay_topo.virtual_w;
      case SM_CYSCREEN:
      case SM_CYVIRTUALSCREEN:
        return g_relay_topo.virtual_h;
      case SM_XVIRTUALSCREEN:
        return g_relay_topo.origin_x;
      case SM_YVIRTUALSCREEN:
        return g_relay_topo.origin_y;
      case SM_CMONITORS:
        return (int)g_relay_topo.count;
      default:
        break;
    }
  }
  return real_GetSystemMetrics ? real_GetSystemMetrics(index) : 0;
}

static void nw_broadcast_display_change(int width, int height,
                                        unsigned int count) {
  if (!SendMessageTimeoutW) {
    return;
  }
  WPARAM bits = 32;
  DWORD_PTR result = 0;
  SendMessageTimeoutW(HWND_BROADCAST, WM_DISPLAYCHANGE, bits,
                      (LPARAM)(DWORD)((width & 0xFFFFu) |
                                      ((height & 0xFFFFu) << 16)),
                      SMTO_ABORTIFHUNG, 1000, &result);
  SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, 0, SMTO_ABORTIFHUNG,
                      1000, &result);
  SendMessageTimeoutW(HWND_BROADCAST, WM_DEVICECHANGE, 0x0007, 0,
                      SMTO_ABORTIFHUNG, 1000, &result);
  char msg[160];
  wsprintfA(msg,
            "native_window: broadcast display change %dx%d monitors=%u",
            width, height, count);
  debug_log(msg);
}

static void nw_publish_relay_topology(const WpNativeWindowState *state) {
  if (!state || state->count == 0 ||
      state->count > NW_MAX_RELAY_DEVICES) {
    return;
  }
  nw_relay_topology next;
  memset(&next, 0, sizeof(next));

  int min_x = 0x7FFFFFFF;
  int min_y = 0x7FFFFFFF;
  int max_x = -0x7FFFFFFF;
  int max_y = -0x7FFFFFFF;
  for (unsigned int i = 0; i < state->count; ++i) {
    const WpNativeWindowScreen *s = &state->screens[i];
    if (s->width <= 0 || s->height <= 0) {
      return;
    }
    RECT r;
    r.left = s->x;
    r.top = s->y;
    r.right = s->x + s->width;
    r.bottom = s->y + s->height;
    if (r.left < min_x) min_x = r.left;
    if (r.top < min_y) min_y = r.top;
    if (r.right > max_x) max_x = r.right;
    if (r.bottom > max_y) max_y = r.bottom;

    nw_relay_monitor *m = &next.monitors[next.count++];
    m->monitor = r;
    m->work = r;
    m->flags = (i == 0) ? MONITORINFOF_PRIMARY : 0u;
    wsprintfW(m->device, L"\\\\.\\DISPLAY%u", i + 1u);
  }

  /*
   * Union with the physical monitors.
   *
   * The portal only publishes screens with a bound capture channel, so a
   * physical monitor that lost its binding is absent from the state file —
   * and a relay that only ever serves the state file's records is chicken
   * and egg: it hides the record-less monitor from WE's detector, the
   * monitor is not rendered, never gets a channel, never gets a record,
   * and a monitor that lost its channel can never get one back.  Seed
   * every physical monitor the state records do not cover — translated
   * from Wine into the state's KScreen coordinates and deduped by rect
   * with the same >=50%-overlap tolerance the state→Wine matching uses —
   * so the relay reaches the full count, WE renders both, both bind, and
   * the count-increase re-apply arm below can actually fire.
   */
  int phys_ox = 0;
  int phys_oy = 0;
  physical_origin(&phys_ox, &phys_oy);
  unsigned int seeded = 0;
  for (unsigned int k = 0;
       k < g_monitor_count && next.count < NW_MAX_RELAY_DEVICES; ++k) {
    const RECT *rect = &g_monitor_rects[k];
    const int sx = rect->left - phys_ox;
    const int sy = rect->top - phys_oy;
    const int sw = rect->right - rect->left;
    const int sh = rect->bottom - rect->top;
    if (sw <= 0 || sh <= 0) {
      continue;
    }
    BOOL covered = FALSE;
    for (unsigned int i = 0; i < next.count; ++i) {
      const RECT *r = &next.monitors[i].monitor;
      if (sx == r->left && sy == r->top && sw == r->right - r->left &&
          sh == r->bottom - r->top) {
        covered = TRUE;
        break;
      }
      const int left = sx > r->left ? sx : r->left;
      const int top = sy > r->top ? sy : r->top;
      const int right = sx + sw < r->right ? sx + sw : r->right;
      const int bottom = sy + sh < r->bottom ? sy + sh : r->bottom;
      if (right > left && bottom > top) {
        const long long overlap = (long long)(right - left) * (bottom - top);
        if (overlap * 2 >= (long long)sw * sh) {
          covered = TRUE;
          break;
        }
      }
    }
    if (covered) {
      continue;
    }
    nw_relay_monitor *m = &next.monitors[next.count];
    m->monitor.left = sx;
    m->monitor.top = sy;
    m->monitor.right = sx + sw;
    m->monitor.bottom = sy + sh;
    m->work = m->monitor;
    m->flags = 0u;
    wsprintfW(m->device, L"\\\\.\\DISPLAY%u", next.count + 1u);
    if (sx < min_x) min_x = sx;
    if (sy < min_y) min_y = sy;
    if (sx + sw > max_x) max_x = sx + sw;
    if (sy + sh > max_y) max_y = sy + sh;
    ++next.count;
    ++seeded;
  }

  next.origin_x = min_x;
  next.origin_y = min_y;
  next.virtual_w = max_x - min_x;
  next.virtual_h = max_y - min_y;
  next.active = TRUE;

  BOOL changed = !g_relay_topo.active || g_relay_topo.count != next.count ||
                 g_relay_topo.origin_x != next.origin_x ||
                 g_relay_topo.origin_y != next.origin_y ||
                 g_relay_topo.virtual_w != next.virtual_w ||
                 g_relay_topo.virtual_h != next.virtual_h;
  for (unsigned int i = 0; !changed && i < next.count; ++i) {
    const RECT *a = &g_relay_topo.monitors[i].monitor;
    const RECT *b = &next.monitors[i].monitor;
    if (memcmp(a, b, sizeof(RECT)) != 0) {
      changed = TRUE;
    }
  }
  if (!changed) {
    return;
  }

  const unsigned int prev_count = g_relay_topo.count;
  const BOOL was_active = g_relay_topo.active;
  g_relay_topo = next;
  nw_broadcast_display_change(next.virtual_w, next.virtual_h, next.count);
  if (seeded > 0) {
    char seed_msg[128];
    wsprintfA(seed_msg,
              "native_window: relay union %u state + %u physical = %u monitors",
              state->count, seeded, next.count);
    debug_log(seed_msg);
  }

  /*
   * A monitor came back after a hot-unplug: WE's own monitor-removal
   * handling paused the wallpaper, and the evaluator's record-apply is
   * gated on the computed play byte *changing* — which it does not, the
   * rules are the same as before the unplug.  Arm the one-shot that
   * poisons the last-applied dword so the next injection forces a
   * re-apply.  Only the increase matters: a decrease is the pause side.
   * The first publish (!was_active) never arms.
   */
  if (was_active && next.count > prev_count) {
    g_reapply_needed = 1;
    char arm_msg[96];
    wsprintfA(arm_msg, "native_window: relay monitors %u->%u, re-apply armed",
              prev_count, next.count);
    debug_log(arm_msg);
  }
}

static BOOL install_display_relay_hooks(void) {
  FARPROC orig = NULL;
  int n = patch_iat_all_modules("USER32.dll", "EnumDisplayMonitors",
                                (FARPROC)(void *)fake_EnumDisplayMonitors,
                                &orig);
  real_EnumDisplayMonitors =
      (BOOL(WINAPI *)(HDC, const RECT *,
                      BOOL(WINAPI *)(HMONITOR, HDC, RECT *, LPARAM), LPARAM))
          orig;
  char msg[160];
  wsprintfA(msg, "native_window: display relay EnumDisplayMonitors patched=%d",
            n);
  debug_log(msg);

  orig = NULL;
  n = patch_iat_all_modules("USER32.dll", "GetMonitorInfoW",
                            (FARPROC)(void *)fake_GetMonitorInfoW, &orig);
  real_GetMonitorInfoW =
      (BOOL(WINAPI *)(HMONITOR, MONITORINFO *))orig;
  wsprintfA(msg, "native_window: display relay GetMonitorInfoW patched=%d", n);
  debug_log(msg);

  orig = NULL;
  n = patch_iat_all_modules("USER32.dll", "EnumDisplayDevicesW",
                            (FARPROC)(void *)fake_EnumDisplayDevicesW, &orig);
  real_EnumDisplayDevicesW =
      (BOOL(WINAPI *)(LPCWSTR, DWORD, DISPLAY_DEVICEW *, DWORD))orig;
  wsprintfA(msg, "native_window: display relay EnumDisplayDevicesW patched=%d",
            n);
  debug_log(msg);

  orig = NULL;
  n = patch_iat_all_modules("USER32.dll", "GetSystemMetrics",
                            (FARPROC)(void *)fake_GetSystemMetrics, &orig);
  real_GetSystemMetrics = (int(WINAPI *)(int))orig;
  wsprintfA(msg, "native_window: display relay GetSystemMetrics patched=%d", n);
  debug_log(msg);

  return real_EnumDisplayMonitors && real_GetMonitorInfoW &&
         real_EnumDisplayDevicesW && real_GetSystemMetrics;
}

/*
 * Parsed-state snapshot for the record-focus repair pass.  The poll thread is
 * the only writer (V2 payloads only; V1/legacy have no screens), the hook
 * thread's repair pass is the only reader.  Mirrors the state screens plus
 * the monitor rects and virtual-screen origin needed to translate between
 * KScreen and Wine coordinates.  The race with the poll thread is the same
 * benign one the mask globals already have: a torn or one-poll-stale read
 * only delays a repair by a cycle.
 */
typedef struct {
  WpNativeWindowScreen screens[WP_NATIVE_WINDOW_STATE_MAX_SCREENS];
  unsigned int screen_count;
  RECT monitors[MAX_TRACKED_MONITORS];
  unsigned int monitor_count;
  int origin_x;
  int origin_y;
  BOOL valid;
} nw_state_snapshot;
static nw_state_snapshot g_state_snapshot;

/* --- semantic PE layout discovery (no hardcoded RVAs) --------------------- */

#define NW_MAX_SECTIONS 16
#define NW_CFG_COUNT 5
#define NW_MAX_CFG_REFS 512
#define NW_MAX_DATA_REFS 128

#define NW_SCN_MEM_EXECUTE 0x20000000u
#define NW_SCN_MEM_READ 0x40000000u
#define NW_SCN_MEM_WRITE 0x80000000u

enum {
  NW_CFG_FOCUS,
  NW_CFG_MAXIMIZED,
  NW_CFG_FULLSCREEN,
  NW_CFG_SLEEP,
  NW_CFG_AUDIO
};

static const char *const k_nw_cfg_strings[NW_CFG_COUNT] = {
    "playbackfocus", "playbackmaximized", "playbackfullscreen",
    "playbacksleep", "playbackaudio"};

typedef struct {
  DWORD rva;
  DWORD size;
  DWORD chars;
  const unsigned char *ptr;
} nw_section;

typedef struct {
  DWORD rva;
  unsigned int key;
} nw_cfg_ref;

typedef struct {
  const unsigned char *image;
  nw_section sec[NW_MAX_SECTIONS];
  unsigned int sec_count;
  DWORD text_lo;
  DWORD text_hi;
  DWORD cfg[NW_CFG_COUNT];
  unsigned int cfg_found;
  nw_cfg_ref refs[NW_MAX_CFG_REFS];
  unsigned int ref_count;
  DWORD eval_lo;
  DWORD eval_hi;
  DWORD detector_rva;
  DWORD state_base;
  DWORD mask_base;
  DWORD sys_flags;
  DWORD audio_gate;
  DWORD audio_cached;
  DWORD audio_helper;
  DWORD record_base_slot;
  DWORD record_end_slot;
  DWORD last_record;
} nw_layout;

static unsigned int nw_rd16(const unsigned char *p) {
  return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static DWORD nw_rd32(const unsigned char *p) {
  return (DWORD)p[0] | ((DWORD)p[1] << 8) | ((DWORD)p[2] << 16) |
         ((DWORD)p[3] << 24);
}

static BOOL nw_parse_sections(nw_layout *l) {
  const unsigned char *img = l->image;
  if (img[0] != 'M' || img[1] != 'Z') {
    return FALSE;
  }
  DWORD pe_off = nw_rd32(img + 0x3c);
  if (pe_off < 0x40 || pe_off > 0x100000u ||
      memcmp(img + pe_off, "PE\0\0", 4) != 0) {
    return FALSE;
  }
  unsigned int nsec = nw_rd16(img + pe_off + 6);
  unsigned int opt_size = nw_rd16(img + pe_off + 20);
  const unsigned char *s = img + pe_off + 24 + opt_size;
  unsigned int i;
  for (i = 0; i < nsec && l->sec_count < NW_MAX_SECTIONS; ++i) {
    const unsigned char *sh = s + i * 40;
    DWORD vsize = nw_rd32(sh + 8);
    DWORD vaddr = nw_rd32(sh + 12);
    DWORD rawsize = nw_rd32(sh + 16);
    DWORD chars = nw_rd32(sh + 36);
    DWORD size = vsize ? vsize : rawsize;
    if (!vaddr || !size || size > 0x4000000u) {
      continue;
    }
    l->sec[l->sec_count].rva = vaddr;
    l->sec[l->sec_count].size = size;
    l->sec[l->sec_count].chars = chars;
    l->sec[l->sec_count].ptr = img + vaddr;
    ++l->sec_count;
  }
  for (i = 0; i < l->sec_count; ++i) {
    if ((l->sec[i].chars & NW_SCN_MEM_EXECUTE) &&
        (l->sec[i].chars & NW_SCN_MEM_READ)) {
      l->text_lo = l->sec[i].rva;
      l->text_hi = l->sec[i].rva + l->sec[i].size;
      return TRUE;
    }
  }
  return FALSE;
}

static const unsigned char *nw_rva_ptr(const nw_layout *l, DWORD rva,
                                       DWORD need) {
  unsigned int i;
  for (i = 0; i < l->sec_count; ++i) {
    const nw_section *s = &l->sec[i];
    if (rva >= s->rva && rva - s->rva <= s->size &&
        need <= s->size - (rva - s->rva)) {
      return s->ptr + (rva - s->rva);
    }
  }
  return NULL;
}

static BOOL nw_writable_data(const nw_layout *l, DWORD rva) {
  unsigned int i;
  for (i = 0; i < l->sec_count; ++i) {
    const nw_section *s = &l->sec[i];
    if (rva >= s->rva && rva - s->rva < s->size) {
      return (s->chars & (NW_SCN_MEM_WRITE | NW_SCN_MEM_EXECUTE)) ==
             NW_SCN_MEM_WRITE;
    }
  }
  return FALSE;
}

static DWORD nw_find_string(const nw_layout *l, const char *str) {
  size_t len = strlen(str);
  unsigned int i;
  for (i = 0; i < l->sec_count; ++i) {
    const nw_section *s = &l->sec[i];
    if ((s->chars & NW_SCN_MEM_EXECUTE) ||
        !(s->chars & NW_SCN_MEM_READ) || s->size <= len + 1) {
      continue;
    }
    DWORD p;
    for (p = 0; p <= s->size - len - 1; ++p) {
      if (s->ptr[p] == 0 && memcmp(s->ptr + p + 1, str, len) == 0 &&
          s->ptr[p + 1 + len] == 0) {
        return s->rva + p + 1;
      }
    }
  }
  return 0;
}

enum {
  NW_INSN_NONE,
  NW_INSN_LEA,
  NW_INSN_STORE32,
  NW_INSN_LOAD32,
  NW_INSN_LOAD64,
  NW_INSN_CALL_REL,
  NW_INSN_CALL_IAT,
  NW_INSN_CMPB,
  NW_INSN_MOVB_STORE,
  NW_INSN_MOVZBL,
  NW_INSN_SHR5
};

typedef struct {
  DWORD target;
  DWORD next;
  unsigned int kind;
  unsigned int reg;
} nw_insn;

static nw_insn nw_decode(const nw_layout *l, DWORD rva) {
  nw_insn out;
  out.target = 0;
  out.next = 0;
  out.kind = NW_INSN_NONE;
  out.reg = 0;
  if (rva + 12 > l->text_hi) {
    return out;
  }
  const unsigned char *p = l->image + rva;
  unsigned int q = 0;

  if (p[0] == 0xff && p[1] == 0x15) {
    out.kind = NW_INSN_CALL_IAT;
    out.next = rva + 6;
    out.target = out.next + (DWORD)(int)nw_rd32(p + 2);
    return out;
  }
  if (p[0] == 0xe8) {
    out.kind = NW_INSN_CALL_REL;
    out.next = rva + 5;
    out.target = out.next + (DWORD)(int)nw_rd32(p + 1);
    return out;
  }
  if (p[0] == 0x80 && p[1] == 0x3d) {
    out.kind = NW_INSN_CMPB;
    out.next = rva + 7;
    out.target = out.next + (DWORD)(int)nw_rd32(p + 2);
    return out;
  }
  if (p[0] == 0xc6 && p[1] == 0x05) {
    out.kind = NW_INSN_MOVB_STORE;
    out.next = rva + 7;
    out.target = out.next + (DWORD)(int)nw_rd32(p + 2);
    return out;
  }
  if (p[0] >= 0x40 && p[0] <= 0x4f) {
    q = 1;
  }
  if (p[q] == 0x0f && p[q + 1] == 0xb6 && (p[q + 2] & 0xc7) == 0x05) {
    out.kind = NW_INSN_MOVZBL;
    out.next = rva + q + 7;
    out.target = out.next + (DWORD)(int)nw_rd32(p + q + 3);
    return out;
  }
  q = (p[0] == 0x48 || p[0] == 0x4c) ? 1 : 0;
  if (p[q] == 0x8d && (p[q + 1] & 0xc7) == 0x05) {
    out.kind = NW_INSN_LEA;
    out.reg = (p[q + 1] >> 3) & 7;
    out.next = rva + q + 6;
    out.target = out.next + (DWORD)(int)nw_rd32(p + q + 2);
    return out;
  }
  q = (p[0] >= 0x40 && p[0] <= 0x4f) ? 1 : 0;
  if (p[q] == 0x89 && (p[q + 1] & 0xc7) == 0x05) {
    out.kind = NW_INSN_STORE32;
    out.reg = (p[q + 1] >> 3) & 7;
    out.next = rva + q + 6;
    out.target = out.next + (DWORD)(int)nw_rd32(p + q + 2);
    return out;
  }
  /*
   * REX.W-only 64-bit RIP-relative load (REX.W 0x48/0x4c + 8b + mod=00/
   * rm=105).  Checked before LOAD32 because that check's REX gate (0x40-0x4f)
   * also matches these shapes; used by the record-table discovery.
   */
  if ((p[0] == 0x48 || p[0] == 0x4c) && p[q] == 0x8b &&
      (p[q + 1] & 0xc7) == 0x05) {
    out.kind = NW_INSN_LOAD64;
    out.reg = (p[q + 1] >> 3) & 7;
    out.next = rva + q + 6;
    out.target = out.next + (DWORD)(int)nw_rd32(p + q + 2);
    return out;
  }
  if (p[q] == 0x8b && (p[q + 1] & 0xc7) == 0x05) {
    out.kind = NW_INSN_LOAD32;
    out.reg = (p[q + 1] >> 3) & 7;
    out.next = rva + q + 6;
    out.target = out.next + (DWORD)(int)nw_rd32(p + q + 2);
    return out;
  }
  if (p[0] == 0xc1 && (p[1] == 0xe8 || p[1] == 0xe9 || p[1] == 0xea ||
                       p[1] == 0xeb) &&
      p[2] == 0x05) {
    out.kind = NW_INSN_SHR5;
    out.next = rva + 3;
  }
  return out;
}

/* Follow each config-string LEA to the RIP-relative store of the parsed value.
 * Multiple code sites (config load / settings UI) may write the same global;
 * pick the most frequently referenced one. */
static BOOL nw_discover_settings(nw_layout *l) {
  unsigned int k;
  for (k = 0; k < NW_CFG_COUNT; ++k) {
    DWORD str_rva = nw_find_string(l, k_nw_cfg_strings[k]);
    if (!str_rva) {
      continue;
    }
    DWORD best_global = 0;
    unsigned int best_count = 0;
    DWORD p;
    for (p = l->text_lo; p + 12 <= l->text_hi; ++p) {
      nw_insn d = nw_decode(l, p);
      if (d.kind != NW_INSN_LEA || d.target != str_rva) {
        continue;
      }
      DWORD q;
      for (q = d.next; q < d.next + 160 && q + 12 <= l->text_hi; ++q) {
        nw_insn s = nw_decode(l, q);
        if (s.kind == NW_INSN_STORE32 && s.reg == 0 &&
            nw_writable_data(l, s.target)) {
          unsigned int hits = 0;
          DWORD r;
          for (r = l->text_lo; r + 12 <= l->text_hi; ++r) {
            nw_insn d2 = nw_decode(l, r);
            if (d2.kind != NW_INSN_LEA || d2.target != str_rva) {
              continue;
            }
            DWORD q2;
            for (q2 = d2.next;
                 q2 < d2.next + 160 && q2 + 12 <= l->text_hi; ++q2) {
              nw_insn s2 = nw_decode(l, q2);
              if (s2.kind == NW_INSN_STORE32 && s2.reg == 0 &&
                  s2.target == s.target) {
                ++hits;
                break;
              }
            }
          }
          if (hits > best_count) {
            best_count = hits;
            best_global = s.target;
          }
          break;
        }
      }
    }
    if (best_global) {
      l->cfg[k] = best_global;
      ++l->cfg_found;
    }
  }
  return l->cfg_found >= 3;
}

static BOOL nw_discover_evaluator(nw_layout *l) {
  DWORD p;
  for (p = l->text_lo; p + 12 <= l->text_hi; ++p) {
    nw_insn d = nw_decode(l, p);
    if (d.kind == NW_INSN_LOAD32 && l->ref_count < NW_MAX_CFG_REFS) {
      unsigned int k;
      for (k = 0; k < NW_CFG_COUNT; ++k) {
        if (l->cfg[k] && d.target == l->cfg[k]) {
          l->refs[l->ref_count].rva = p;
          l->refs[l->ref_count].key = k;
          ++l->ref_count;
          break;
        }
      }
    }
  }
  unsigned int best_distinct = 0;
  unsigned int best_idx = 0;
  unsigned int i;
  for (i = 0; i < l->ref_count; ++i) {
    unsigned int j;
    unsigned int seen = 0;
    DWORD lo = l->refs[i].rva - 0x300;
    DWORD hi = l->refs[i].rva + 0x600;
    for (j = 0; j < l->ref_count; ++j) {
      if (l->refs[j].rva >= lo && l->refs[j].rva <= hi) {
        seen |= 1u << l->refs[j].key;
      }
    }
    unsigned int distinct = 0;
    for (j = 0; j < NW_CFG_COUNT; ++j) {
      if (seen & (1u << j)) {
        ++distinct;
      }
    }
    if (distinct > best_distinct) {
      best_distinct = distinct;
      best_idx = i;
    }
  }
  if (best_distinct < 3) {
    return FALSE;
  }
  DWORD lo = l->refs[best_idx].rva - 0x300;
  DWORD hi = l->refs[best_idx].rva + 0x600;
  DWORD cluster_lo = 0xffffffffu;
  DWORD cluster_hi = 0;
  for (i = 0; i < l->ref_count; ++i) {
    if (l->refs[i].rva >= lo && l->refs[i].rva <= hi) {
      if (l->refs[i].rva < cluster_lo) {
        cluster_lo = l->refs[i].rva;
      }
      if (l->refs[i].rva > cluster_hi) {
        cluster_hi = l->refs[i].rva;
      }
    }
  }
  l->eval_lo = cluster_lo > 0x80 ? cluster_lo - 0x80 : l->text_lo;
  l->eval_hi = cluster_hi + 0x600;
  if (l->eval_lo < l->text_lo) {
    l->eval_lo = l->text_lo;
  }
  if (l->eval_hi > l->text_hi) {
    l->eval_hi = l->text_hi;
  }
  return TRUE;
}

/* The detector is the function called by the evaluator that calls
 * GetForegroundWindow / EnumWindows via the IAT.  Compare IAT slot contents
 * against GetProcAddress at runtime; no import table RVAs are needed. */
static BOOL nw_discover_detector(nw_layout *l) {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (!user32) {
    return FALSE;
  }
  const void *fg = (const void *)GetProcAddress(user32, "GetForegroundWindow");
  const void *ew = (const void *)GetProcAddress(user32, "EnumWindows");
  if (!fg || !ew) {
    return FALSE;
  }

  DWORD best_score = 0;
  DWORD best_iat = 0;
  DWORD best_call_site = 0;
  DWORD best_target = 0;
  DWORD p;
  for (p = l->eval_lo; p + 12 <= l->eval_hi; ++p) {
    nw_insn d = nw_decode(l, p);
    if (d.kind != NW_INSN_CALL_REL || d.target < l->text_lo ||
        d.target >= l->text_hi) {
      continue;
    }
    DWORD score = 0;
    DWORD iat_calls = 0;
    DWORD q;
    DWORD body_end = d.target + 0x800;
    if (body_end > l->text_hi) {
      body_end = l->text_hi;
    }
    for (q = d.target; q + 12 <= body_end; ++q) {
      if (q > d.target && l->image[q - 1] == 0xcc &&
          l->image[q] == 0xcc) {
        break;
      }
      nw_insn c = nw_decode(l, q);
      if (c.kind == NW_INSN_CALL_IAT) {
        const unsigned char *slot = nw_rva_ptr(l, c.target, sizeof(void *));
        if (slot) {
          const void *fn;
          memcpy(&fn, slot, sizeof(fn));
          if (fn == fg || fn == ew) {
            score += 10;
          }
        }
        ++iat_calls;
      }
    }
    if (score > best_score ||
        (score && score == best_score && iat_calls > best_iat)) {
      best_score = score;
      best_iat = iat_calls;
      best_call_site = p;
      best_target = d.target;
    }
  }
  if (!best_score) {
    return FALSE;
  }

  /* The first argument (RCX in x64) is the state struct pointer, loaded with
   * a RIP-relative LEA right before the call. */
  DWORD state_base = 0;
  DWORD start = best_call_site > 24 ? best_call_site - 24 : l->text_lo;
  for (p = start; p < best_call_site; ++p) {
    nw_insn d = nw_decode(l, p);
    if (d.kind == NW_INSN_LEA && d.reg == 1 && d.next == best_call_site &&
        nw_writable_data(l, d.target)) {
      state_base = d.target;
      break;
    }
  }
  if (!state_base) {
    return FALSE;
  }
  l->detector_rva = best_target;
  l->state_base = state_base;
  return TRUE;
}

/* Confirm that the detector writes to [base register + off] (x64 ModRM
 * mod=01 stores with disp8 == off). */
static BOOL nw_detector_stores_offset(const nw_layout *l, DWORD off) {
  DWORD end = l->detector_rva + 0x800;
  if (end > l->text_hi) {
    end = l->text_hi;
  }
  DWORD q;
  for (q = l->detector_rva; q + 4 <= end; ++q) {
    if (q > l->detector_rva && l->image[q - 1] == 0xcc &&
        l->image[q] == 0xcc) {
      break;
    }
    const unsigned char *p = l->image + q;
    unsigned int pre = (p[0] >= 0x40 && p[0] <= 0x4f) ? 1u : 0u;
    if (p[pre] == 0x89 && (p[pre + 1] & 0xc0) == 0x40 &&
        (p[pre + 1] & 0x07) != 0x04 && (p[pre + 1] & 0x07) != 0x05 &&
        p[pre + 2] == (unsigned char)off) {
      return TRUE;
    }
  }
  return FALSE;
}

static BOOL nw_contains_rva(const DWORD *arr, unsigned int count, DWORD rva) {
  unsigned int i;
  for (i = 0; i < count; ++i) {
    if (arr[i] == rva) {
      return TRUE;
    }
  }
  return FALSE;
}

static void nw_discover_masks(nw_layout *l) {
  DWORD loads[NW_MAX_DATA_REFS];
  unsigned int count = 0;
  DWORD p;
  for (p = l->eval_lo; p + 12 <= l->eval_hi && count < NW_MAX_DATA_REFS; ++p) {
    nw_insn d = nw_decode(l, p);
    if (d.kind == NW_INSN_LOAD32 && d.target >= l->state_base &&
        d.target - l->state_base < 0x40 && (d.target & 3) == 0 &&
        nw_writable_data(l, d.target) &&
        !nw_contains_rva(loads, count, d.target)) {
      loads[count++] = d.target;
    }
  }
  unsigned int i;
  for (i = 0; i < count; ++i) {
    DWORD a = loads[i];
    if (a - l->state_base < 0x10) {
      continue;
    }
    if (nw_contains_rva(loads, count, a + 4) &&
        nw_contains_rva(loads, count, a + 8) &&
        nw_detector_stores_offset(l, a - l->state_base) &&
        nw_detector_stores_offset(l, a + 4 - l->state_base) &&
        nw_detector_stores_offset(l, a + 8 - l->state_base)) {
      l->mask_base = a;
      return;
    }
  }
}

/* Screen-off is system flag bit 0x20; locate the SHR-by-5 in the evaluator
 * and the nearby state-adjacent DWORD it comes from. */
static void nw_discover_sys_flags(nw_layout *l) {
  DWORD p;
  for (p = l->eval_lo; p + 12 <= l->eval_hi; ++p) {
    if (nw_decode(l, p).kind != NW_INSN_SHR5) {
      continue;
    }
    DWORD lo = p > 64 ? p - 64 : l->eval_lo;
    DWORD hi = p + 16 < l->eval_hi ? p + 16 : l->eval_hi;
    DWORD q;
    for (q = lo; q + 12 <= hi; ++q) {
      nw_insn d = nw_decode(l, q);
      if (d.kind == NW_INSN_LOAD32 && d.target < l->state_base &&
          l->state_base - d.target <= 0x40 && nw_writable_data(l, d.target)) {
        l->sys_flags = d.target;
        return;
      }
    }
  }
}

/* Audio condition (playbackaudio): evaluator checks a gate byte; if set it
 * either calls the WASAPI helper (returns active in al, rcx=audio object) or
 * reads a cached activity byte.  Under Proton the WASAPI helper can't see
 * native PipeWire streams, so we discover both bytes and the helper call and
 * force the result when the portal reports native audio active.
 *
 * Pattern (semantic, within evaluator window):
 *   cmpb $0, [gate]      ; gate byte, also cleared via MOVB elsewhere
 *   je   skip
 *   test sil,sil
 *   je   read_cached
 *   lea  rdx,[rip]       ; args
 *   lea  rcx,[rip]       ; audio object (= gate)
 *   call rel32           ; helper -> result in al
 *   jmp  test
 * read_cached:
 *   movzbl eax,[cached]  ; cached result (gate+0x70 on observed builds)
 * test:
 *   test al,al
 */
static void nw_discover_audio(nw_layout *l) {
  DWORD p;
  for (p = l->eval_lo; p + 12 <= l->eval_hi; ++p) {
    nw_insn d = nw_decode(l, p);
    if (d.kind != NW_INSN_CMPB || !nw_writable_data(l, d.target)) {
      continue;
    }
    /* Gate should be cleared somewhere in .text (WE resets it). */
    BOOL cleared = FALSE;
    DWORD q;
    for (q = l->text_lo; q + 12 <= l->text_hi; ++q) {
      nw_insn s = nw_decode(l, q);
      if (s.kind == NW_INSN_MOVB_STORE && s.target == d.target) {
        cleared = TRUE;
        break;
      }
    }
    if (!cleared) {
      continue;
    }

    /* Look ahead for helper call and cached movzbl result. */
    DWORD helper = 0;
    DWORD cached = 0;
    for (q = p; q < p + 96 && q + 12 <= l->eval_hi; ++q) {
      nw_insn s = nw_decode(l, q);
      if (s.kind == NW_INSN_CALL_REL && !helper && s.target >= l->text_lo &&
          s.target < l->text_hi) {
        helper = s.target;
      } else if (s.kind == NW_INSN_MOVZBL && !cached &&
                 nw_writable_data(l, s.target)) {
        cached = s.target;
      }
    }
    if (cached) {
      l->audio_gate = d.target;
      l->audio_cached = cached;
      l->audio_helper = helper;
      return;
    }
  }
}

/*
 * Per-window record table: the evaluator head loads its base and end pointers
 * with two adjacent REX.W RIP-relative qword loads whose targets are 8 bytes
 * apart, then walks the table with a stride-0x28 loop gated on the record
 * type DWORD at +0x24 (4 = window record).  Find the slot pair and confirm
 * the stride walk nearby; the repair pass reads the live table pointers from
 * the slots at hook time, so no table contents are needed at discovery.
 */
static void nw_discover_records(nw_layout *l) {
  /* The pair sits in the evaluator head, which can precede the settings-store
   * cluster that bounds eval_lo; give the scan 0x400 of slack toward the
   * function head.  The exact target+8 pair plus the type check keep false
   * positives out. */
  DWORD lo =
      l->eval_lo > l->text_lo + 0x400 ? l->eval_lo - 0x400 : l->text_lo;
  DWORD p;
  unsigned int candidates = 0;
  DWORD first_candidate = 0;
  for (p = lo; p + 14 <= l->eval_hi; ++p) {
    nw_insn a = nw_decode(l, p);
    if (a.kind != NW_INSN_LOAD64 || !nw_writable_data(l, a.target)) {
      continue;
    }
    ++candidates;
    if (!first_candidate) {
      first_candidate = a.target;
    }
    /* The pair need not be byte-adjacent; scan a small window for the
     * second load (observed gap: 3 bytes). */
    DWORD q;
    for (q = a.next; q < a.next + 0x10 && q + 12 <= l->eval_hi; ++q) {
      nw_insn b = nw_decode(l, q);
      if (b.kind != NW_INSN_LOAD64 || b.target != a.target + 8 ||
          !nw_writable_data(l, b.target)) {
        continue;
      }
      DWORD r;
      for (r = q; r < q + 0x100 && r + 12 <= l->eval_hi; ++r) {
        const unsigned char *s = l->image + r;
        /* cmp [reg+0x24], 4 — 83 /7 disp8 imm8 (any base register):
         * ModR/M is mod=01, reg=111, rm=don't-care → (b & 0xF8) == 0x78. */
        if (s[0] == 0x83 && (s[1] & 0xF8) == 0x78 && s[2] == 0x24 &&
            s[3] == 0x04) {
          l->record_base_slot = a.target;
          l->record_end_slot = b.target;
          return;
        }
      }
    }
  }
  if (!l->record_base_slot) {
    char msg[192];
    wsprintfA(msg,
              "native_window: records scan found nothing lo=0x%x "
              "eval_lo=0x%x eval_hi=0x%x candidates=%u first=0x%x",
              lo, l->eval_lo, l->eval_hi, candidates, first_candidate);
    debug_log(msg);
  }
}

/*
 * The record-apply section of the evaluator gates on a change of the
 * last-applied play byte: it loads the stored dword, compares it with the
 * freshly computed value, and only re-applies the record when they differ.
 * On a rule-lookup miss it stores -1 — the "no record" sentinel — back.
 * Fingerprint all three shapes against one writable-data target: the -1
 * sentinel store (C7 05 disp32 FFFFFFFF), a LOAD32 of the target, and a
 * register STORE32 of the target.  The change gate reads the target from
 * inside the evaluator, so the LOAD32 must fall within the eval window;
 * the write-back precedes the miss sentinel, so the STORE32 is required
 * within 0x1200 below it.  The window restriction also disambiguates
 * against unrelated -1 sentinels elsewhere in .text.  Exactly one
 * candidate → l->last_record; anything else fails closed (no re-apply
 * trigger).
 */
static void nw_discover_record_apply(nw_layout *l) {
  unsigned int candidates = 0;
  DWORD first_candidate = 0;
  DWORD p;
  for (p = l->text_lo; p + 10 <= l->text_hi; ++p) {
    const unsigned char *s = l->image + p;
    if (s[0] != 0xc7 || s[1] != 0x05 || nw_rd32(s + 6) != 0xffffffffu) {
      continue;
    }
    DWORD target = p + 10 + (DWORD)(int)nw_rd32(s + 2);
    if (!nw_writable_data(l, target)) {
      continue;
    }
    unsigned int has_load = 0, has_store = 0;
    DWORD q;
    for (q = l->eval_lo; q + 12 <= l->eval_hi; ++q) {
      nw_insn d = nw_decode(l, q);
      if (d.kind == NW_INSN_LOAD32 && d.target == target) {
        has_load = 1;
        break;
      }
    }
    if (has_load) {
      DWORD wlo = p > 0x1200 ? p - 0x1200 : l->text_lo;
      for (q = wlo; q + 12 <= p; ++q) {
        nw_insn d = nw_decode(l, q);
        if (d.kind == NW_INSN_STORE32 && d.target == target) {
          has_store = 1;
          break;
        }
      }
    }
    if (has_load && has_store) {
      ++candidates;
      if (candidates == 1) {
        first_candidate = target;
      }
    }
  }
  if (candidates == 1) {
    l->last_record = first_candidate;
  } else if (candidates > 1) {
    char msg[128];
    wsprintfA(msg, "native_window: record-apply scan ambiguous (%u)",
              candidates);
    debug_log(msg);
  }
}

static nw_layout g_layout;

static BOOL nw_discover(nw_layout *l) {
  memset(l, 0, sizeof(*l));
  l->image = (const unsigned char *)GetModuleHandleW(NULL);
  if (!l->image || !nw_parse_sections(l)) {
    return FALSE;
  }
  if (!nw_discover_settings(l) || !nw_discover_evaluator(l) ||
      !nw_discover_detector(l)) {
    return FALSE;
  }
  nw_discover_records(l);
  nw_discover_record_apply(l);
  nw_discover_masks(l);
  nw_discover_sys_flags(l);
  nw_discover_audio(l);
  return TRUE;
}

/* --- portal state file / mask mapping ------------------------------------- */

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
  (void)dc;
  (void)data;
  if (g_monitor_count < MAX_TRACKED_MONITORS) {
    g_monitor_rects[g_monitor_count] = *rect;
    g_monitor_handles[g_monitor_count] = (ULONG_PTR)monitor;
    ++g_monitor_count;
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
  /* per-poll counter: the 5 s log line reports only this pass */
  g_unmapped_screens = 0;

  unsigned int screen_count = state->count;
  if (screen_count > WP_NATIVE_WINDOW_STATE_MAX_SCREENS) {
    screen_count = WP_NATIVE_WINDOW_STATE_MAX_SCREENS;
  }
  if (screen_count == 0) {
    return;
  }

  /*
   * The portal writes global (KScreen) coordinates; EnumDisplayMonitors
   * returns Wine virtual-screen coordinates.  The two spaces are related by
   * a pure translation: Wine = KScreen + origin, where origin is the
   * physical Wine virtual-screen origin (physical_origin()).  A hot-unplug
   * can re-base the remaining output in Wine (it moves to its own origin)
   * while KScreen keeps the global offset, but the translation still holds,
   * and the poll thread re-enumerates the rects every pass, so they are
   * never stale.  Do not align by the state's own left/top edge instead:
   * the state may cover only a subset of the monitors (screens without a
   * bound capture channel are omitted), and min-edge alignment then shifts
   * every screen into empty space.
   */
  int origin_x = 0;
  int origin_y = 0;
  physical_origin(&origin_x, &origin_y);

  unsigned int matched = 0;
  unsigned int i;
  for (i = 0; i < screen_count; ++i) {
    const WpNativeWindowScreen *screen = &state->screens[i];
    const int x = origin_x + screen->x;
    const int y = origin_y + screen->y;
    const int width = screen->width;
    const int height = screen->height;
    unsigned int j;
    unsigned int best = g_monitor_count;
    long long best_overlap = 0;
    for (j = 0; j < g_monitor_count; ++j) {
      const RECT *rect = &g_monitor_rects[j];
      if (x == rect->left && y == rect->top &&
          width == rect->right - rect->left &&
          height == rect->bottom - rect->top) {
        best = j;
        break;
      }
      /*
       * Fallback for small geometry drift between the two coordinate
       * spaces (fractional scaling, rounding): accept the rect with the
       * largest overlap when it covers at least half of the state screen.
       */
      const int left = x > rect->left ? x : rect->left;
      const int top = y > rect->top ? y : rect->top;
      const int right = x + width < rect->right ? x + width : rect->right;
      const int bottom =
          y + height < rect->bottom ? y + height : rect->bottom;
      if (right > left && bottom > top) {
        const long long overlap = (long long)(right - left) * (bottom - top);
        if (overlap > best_overlap &&
            overlap * 2 >= (long long)width * height) {
          best_overlap = overlap;
          best = j;
        }
      }
    }
    if (best == g_monitor_count) {
      /*
       * Origin-equality last resort: the state screen and the Wine monitor
       * share the translated top-left but disagree on size.  That is the
       * screen-off/re-enable signature: the output was blanked, Wine lost
       * the X connection and fell back to a single 1024x768 handle-0 ghost,
       * and on re-enable the slot came back at the fallback geometry instead
       * of the output's real mode.  The >=50%-overlap test can never pass
       * against a 1024x768 ghost, so the slot would read as dead forever and
       * the dead-monitor pass would pin it focused — its wallpaper muted
       * (or, with stale record indices, the *survivor's* muted instead).
       * Same slot, drifted geometry: accept it.  Only reached when neither
       * the exact test nor the overlap fallback matched.
       */
      unsigned int k;
      for (k = 0; k < g_monitor_count; ++k) {
        if (x == g_monitor_rects[k].left && y == g_monitor_rects[k].top) {
          best = k;
          break;
        }
      }
    }
    if (best < g_monitor_count) {
      if (best < 32) {
        matched |= 1u << best;
        if (screen->flags & WP_NATIVE_WINDOW_FLAG_FULLSCREEN) {
          *fullscreenMask |= 1u << best;
        }
        if (screen->flags & WP_NATIVE_WINDOW_FLAG_MAXIMIZED) {
          *maximizedMask |= 1u << best;
        }
        if (screen->flags & WP_NATIVE_WINDOW_FLAG_FOCUSED) {
          *focusMask |= 1u << best;
        }
      }
    } else {
      ++g_unmapped_screens;
    }
  }

  /*
   * A Wine monitor that no state screen landed on is one the portal no longer
   * sees: a hot-unplugged output whose wallpaper window KWin re-based into
   * empty space, while WE keeps evaluating it against a monitor it believes
   * still exists.  A dead monitor is never the focus screen, so a "play when
   * unfocused" wallpaper on it would stay permanently unmuted and audible.
   * Report every dead monitor as focused so its wallpaper stays muted and only
   * the surviving screens' wallpapers keep running.  Skipped when nothing
   * mapped at all, so a confused topology cannot mark every monitor dead.
   */
  unsigned int dead = 0;
  if (matched != 0) {
    unsigned int k;
    for (k = 0; k < g_monitor_count && k < 32; ++k) {
      if (!(matched & (1u << k))) {
        dead |= 1u << k;
        *focusMask |= 1u << k;
      }
    }
  }
  g_dead_monitors = dead;
}

/*
 * Publish the parsed state for the hook thread's repair pass.  V2 payloads
 * only: the repair requires state screens to true-match the monitor rects
 * against, and V1/legacy payloads either carry no screens or no reliable
 * per-screen flags, so those branches invalidate the snapshot instead.  The
 * monitor rects and virtual-screen origin are re-read here so the snapshot
 * always pairs the state screens with the rects of the same poll.
 */
static void update_state_snapshot(const WpNativeWindowState *state) {
  nw_state_snapshot *snap = &g_state_snapshot;
  unsigned int count = state->count;
  if (count > WP_NATIVE_WINDOW_STATE_MAX_SCREENS) {
    count = WP_NATIVE_WINDOW_STATE_MAX_SCREENS;
  }
  memset(snap->screens, 0, sizeof(snap->screens));
  memcpy(snap->screens, state->screens, count * sizeof(WpNativeWindowScreen));
  snap->screen_count = count;
  snap->monitor_count = g_monitor_count;
  memcpy(snap->monitors, g_monitor_rects, g_monitor_count * sizeof(RECT));
  physical_origin(&snap->origin_x, &snap->origin_y);
  snap->valid = TRUE;
}

/* Defined below, next to the record-table repair; the poll thread's 5 s log
 * calls both, so they need prototypes up here. */
static void dump_record_object(const char *tag);
static void recobj_summary(char *out);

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

    /*
     * Hot-unplug and KScreen repositioning change the monitor topology, so
     * re-enumerate every poll instead of trusting the launch-time rects.
     * The rects are only read on this thread, so this is race-free.  Log
     * changes against the previous snapshot for diagnostics.
     */
    refresh_monitor_rects();
    if (!g_snapshot_valid || g_snapshot_count != g_monitor_count ||
        memcmp(g_snapshot_rects, g_monitor_rects,
               g_monitor_count * sizeof(RECT)) != 0) {
      g_snapshot_count = g_monitor_count;
      g_snapshot_valid = TRUE;
      memcpy(g_snapshot_rects, g_monitor_rects,
             g_monitor_count * sizeof(RECT));
      char topo_msg[512];
      int off = wsprintfA(topo_msg, "native_window: topology changed: %u ",
                          g_monitor_count);
      unsigned int k;
      for (k = 0; k < g_monitor_count && off < 400; ++k) {
        off += wsprintfA(topo_msg + off, "%s(%d,%d %dx%d)", k == 0 ? "" : " ",
                         g_monitor_rects[k].left, g_monitor_rects[k].top,
                         g_monitor_rects[k].right - g_monitor_rects[k].left,
                         g_monitor_rects[k].bottom - g_monitor_rects[k].top);
      }
      for (k = 0; k < g_monitor_count && off < 490; ++k) {
        off += wsprintfA(topo_msg + off, " h=%08x%08x",
                         (unsigned int)((ULONG_PTR)g_monitor_handles[k] >> 32),
                         (unsigned int)g_monitor_handles[k]);
      }
      debug_log(topo_msg);
    }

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
          update_state_snapshot(&state);
          nw_publish_relay_topology(&state);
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
          g_state_snapshot.valid = FALSE;
          g_fullscreen_mask = fs;
          g_maximized_mask = mx;
          g_focus_mask = 0;
          g_audio_active = 0;
          g_screen_off = 0;
        } else {
          /* Legacy 8-byte, channel-indexed payload. */
          g_fullscreen_mask = ((const unsigned int *)payload)[0];
          g_maximized_mask = ((const unsigned int *)payload)[1];
          g_state_snapshot.valid = FALSE;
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
                "dead=0x%x fs=%u mx=%u focus=%u audio=%u screen_off=%u "
                "repair=0x%x rec=0x%x off=0x%x mask=0x%x",
                g_hook_calls, g_monitor_count, g_unmapped_screens,
                g_dead_monitors, g_fullscreen_mask, g_maximized_mask,
                g_focus_mask, g_audio_active, g_screen_off, g_repair_mask,
                g_record_repair, g_screen_off_monitors,
                g_focus_addr ? *g_focus_addr : 0u);
      debug_log(msg);
      /*
       * Rule-store summary: the record table reads NULL from birth, so the
       * 5 s line carries a compact snapshot of the object's containers.  A
       * change (map populated, list filled, table resolved, apply struct
       * attached) triggers the full dump so the screen-off forensics see the
       * rule store evolve without a manual restart.
       */
      {
        static char prev_sum[320];
        static BOOL prev_sum_valid;
        char sum[320];
        recobj_summary(sum);
        /*
         * The summary is recomputed on every detector call, but it only
         * changes when the rule store evolves.  Log it on the first pass and
         * on change only; the per-call copy was flooding the debug log.
         */
        if (!prev_sum_valid || strcmp(prev_sum, sum) != 0) {
          debug_log(sum);
          if (prev_sum_valid) {
            dump_record_object("chg");
          }
        }
        memcpy(prev_sum, sum, sizeof(prev_sum));
        prev_sum_valid = TRUE;
      }
    }
  }
}

/*
 * Does state screen `screen` land exactly on Wine monitor `mon` under the
 * origin-offset translation (Wine = KScreen + physical origin)?  Shared
 * by the dead-monitor check and the state-mask index translation.
 */
static BOOL screen_matches_monitor(const nw_state_snapshot *snap,
                                   unsigned int screen, unsigned int mon) {
  const WpNativeWindowScreen *s = &snap->screens[screen];
  const RECT *r = &snap->monitors[mon];
  const int x = snap->origin_x + s->x;
  const int y = snap->origin_y + s->y;
  if (x == r->left && y == r->top &&
      (unsigned int)s->width == (unsigned int)(r->right - r->left) &&
      (unsigned int)s->height == (unsigned int)(r->bottom - r->top)) {
    return TRUE;
  }
  /*
   * Origin-equality last resort (see masks_from_state): a re-enabled output
   * that Wine re-enumerated at its 1024x768 fallback shares the slot's
   * translated origin but not its size.  Without this the repair pass would
   * count the slot dead and re-OR its focus bit every poll.
   */
  return x == r->left && y == r->top;
}

/*
 * Repair: OR focus bits for Wine monitors the portal no longer sees.
 *
 * masks_from_state's dead-monitor check is defeated after a hot-unplug by its
 * own >=50%-overlap fallback: KWin re-bases the unplugged output's wallpaper
 * window into empty space, Wine keeps a stale monitor rect, and a surviving
 * state screen of different geometry lands on the stale rect through the
 * fallback, so the stale monitor never counts as "uncovered".  The detector
 * then freezes its focus mask (its monitor-map lookup misses on the stale
 * HMONITOR), and a "play when unfocused" wallpaper on the dead monitor stays
 * unmuted and audible.
 *
 * This pass re-checks every Wine monitor against the state screens with an
 * exact-match-only translation (Wine = KScreen + SM_[XY]VIRTUALSCREEN), so a
 * monitor that only the fallback would have mapped counts as dead.  A dead
 * monitor is never the focus screen, so OR'ing its focus bit makes WE's own
 * playback rules mute it.  OR-only, never clears; skipped entirely when no
 * state screen matches exactly, so a confused topology cannot mark every
 * monitor dead.
 *
 * *matched_out also reports which monitors DID land on a state screen; the
 * record-table pass re-announces the disconnect there, where a record is an
 * orphan when its HMONITOR is no longer enumerated or its index names a dead
 * monitor.
 */
static unsigned int truly_dead_monitors(const nw_state_snapshot *snap,
                                        unsigned int *matched_out) {
  unsigned int dead = 0;
  unsigned int matched = 0;
  unsigned int i;
  unsigned int j;
  for (j = 0; j < snap->monitor_count && j < MAX_TRACKED_MONITORS; ++j) {
    for (i = 0; i < snap->screen_count; ++i) {
      if (screen_matches_monitor(snap, i, j)) {
        matched |= 1u << j;
        break;
      }
    }
  }
  *matched_out = matched;
  if (matched == 0) {
    return 0;
  }
  for (j = 0; j < snap->monitor_count && j < MAX_TRACKED_MONITORS; ++j) {
    if (!(matched & (1u << j))) {
      dead |= 1u << j;
    }
  }
  return dead;
}

/*
 * Screen-off repair: which Wine monitors carry the *powered-off* screen?
 *
 * The watcher seeds its state screens from QGuiApplication::screens(), and a
 * DPMS-off output still has a QScreen, so after a power-off the state file
 * keeps listing the off screen at its KScreen rect — the global screen_off
 * flag is the only off signal in the wire format (per-screen flags are
 * FULLSCREEN/MAXIMIZED/FOCUSED only).  Wine's re-base on power-off keeps the
 * *off* output and drops the on one, so the off output's Wine monitor is a
 * *matched* monitor — truly_dead_monitors() finds nothing — while the on
 * screen is unmapped and is the FOCUSED one.
 *
 * So under screen_off, a matched Wine monitor whose matched state screen
 * lacks FOCUSED is the off one — but only when the two guards below hold:
 *
 *  - *Some* state screen carries FOCUSED.  With the saver active and no
 *    focus owner, the on screen's state screen lacks FOCUSED too, and
 *    "matched + unfocused" no longer singles out the off one (a WE spawned
 *    while the output was already off never enumerates it, so its on screen
 *    is the only monitor and would be flagged and muted wrongly).
 *  - *At least one* state screen is unmapped.  The dropped on screen is the
 *    evidence that Wine re-based onto the off output; with every screen
 *    mapped, no off output is in the monitor list at all.
 *
 * Both guards fail closed: a confused topology or a saver-only state marks
 * nothing.  The result is ANDed with `matched` for the same reason.  The
 * caller clears the monitor's detector audio bit from the shared
 * focus+audio dword (the detector keeps reporting the off output's
 * persistent WASAPI session, which is the leak) and ORs it into the repair
 * set so the focus gate mutes it exactly like a hot-unplug.
 */
static unsigned int screen_off_monitors(const nw_state_snapshot *snap,
                                        unsigned int matched) {
  unsigned int off = 0;
  unsigned int focused_any = 0;
  unsigned int any_unmapped = 0;
  unsigned int i;
  unsigned int j;
  for (i = 0; i < snap->screen_count; ++i) {
    BOOL mapped = FALSE;
    if (snap->screens[i].flags & WP_NATIVE_WINDOW_FLAG_FOCUSED) {
      focused_any = 1;
    }
    for (j = 0; j < snap->monitor_count && j < MAX_TRACKED_MONITORS; ++j) {
      if (screen_matches_monitor(snap, i, j)) {
        mapped = TRUE;
        break;
      }
    }
    if (!mapped) {
      any_unmapped = 1;
    }
  }
  if (!focused_any || !any_unmapped) {
    return 0;
  }
  for (j = 0; j < snap->monitor_count && j < MAX_TRACKED_MONITORS; ++j) {
    for (i = 0; i < snap->screen_count; ++i) {
      if (screen_matches_monitor(snap, i, j)) {
        if (!(snap->screens[i].flags & WP_NATIVE_WINDOW_FLAG_FOCUSED)) {
          off |= 1u << j;
        }
        break;
      }
    }
  }
  return off & matched;
}

/*
 * Is a HMONITOR still enumerated by EnumDisplayMonitors?  The handle list is
 * maintained by the poll thread (same benign race as the rect table); the
 * caller only consults it while g_monitor_count > 0.
 */
static BOOL monitor_handle_in_list(ULONG_PTR hmon) {
  unsigned int i;
  unsigned int count = g_monitor_count;
  for (i = 0; i < count && i < MAX_TRACKED_MONITORS; ++i) {
    if (g_monitor_handles[i] == hmon) {
      return TRUE;
    }
  }
  return FALSE;
}

/* --- record-object diagnostic dump ---------------------------------------- */

/*
 * Final-apply (0x150AC0 in 2.9.74) walks the rule-store object whose +0x138
 * field is the record-table slot pair the discovery finds, so the object base
 * is record_base_slot - 0x138.  The table reads NULL from process birth, and
 * which final-apply block is then live — the +0x138 per-record walk with the
 * obj+0x20 map (the only path that ORs 1<<record-index into the focus mask),
 * the obj+0x28 list walk with the obj+0xF8 map (global rules only, mask =
 * -1), or neither — is decided by live container state that only an
 * in-process read can see.  Dump the object once at boot, again on a
 * NULL->valid table transition, and whenever the 5 s summary changes.
 *
 * Layout (decoded from 0x150AC0 / 0x150D40 / 0x150F50 / 0x81060, WE 2.9.74):
 *   +0x00 own string (base at +0x00: data +0x00, len +0x10, cap +0x18;
 *        cap <= 7 → inline at base, else heap pointer at base)
 *   +0x20 map1 (sentinel +0x08, buckets +0x18, mask +0x30; bucket i:
 *        arr[i+1] == sentinel → empty, chain from arr[i+1] to arr[i] via
 *        node+0x08; node string base at node+0x10, pair vector at +0x30/+0x38)
 *   +0x28 list head (pointer to a head node; head+0x00 = first node, == head
 *        → empty; list-node next at +0x00, string base at +0x10, pair vector
 *        at +0x30/+0x38)
 *   +0x30 gate (nonzero, or +0x60 != +0x68, admits final-apply)
 *   +0x60/+0x68 second vector (stride 0x48)
 *   +0x80/+0x90/+0xA8 bucket-list sentinel/array/mask (node: +0x08 next,
 *        +0x10 key DWORD, string base at +0x18)
 *   +0xB8 map3 (+0xC0 its sentinel)   +0xF8 map2   +0x100 saved field
 *   +0x138/+0x140 record table (stride 0x28)   +0x150 vector
 * The 0x648410 apply struct and 0x647308 list are 2.9.74 RVAs from the
 * evaluator disassembly; diagnostic only, never load-bearing.
 */

#define NW_HI32(v) (unsigned int)((ULONG_PTR)(v) >> 32)
#define NW_LO32(v) (unsigned int)(ULONG_PTR)(v)

static ULONG_PTR nw_q(const unsigned char *p) {
  ULONG_PTR v;
  memcpy(&v, p, sizeof(v));
  return v;
}

/* SSO string at `base` (data at base+0x00, len +0x10, cap +0x18). */
static void nw_str(const unsigned char *base, char *out, DWORD out_len) {
  ULONG_PTR len = nw_q(base + 0x10);
  ULONG_PTR cap = nw_q(base + 0x18);
  const unsigned char *data =
      (cap <= 7) ? base : (const unsigned char *)nw_q(base);
  DWORD i = 0;
  if (data && len && len < 0x100) {
    for (; i < len && i + 1 < out_len; ++i) {
      char c = (char)data[i];
      out[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
    }
  }
  out[i] = '\0';
}

static int nw_pairs(char *msg, int off, ULONG_PTR begin, ULONG_PTR end,
                    int max) {
  ULONG_PTR p = begin;
  int n = 0;
  while (p + 8 <= end && n < max && off < 900) {
    off += wsprintfA(msg + off, " %u:%d", *(const DWORD *)p,
                     *(const DWORD *)(p + 4));
    p += 8;
    ++n;
  }
  return off;
}

static void nw_dump_list(const char *tag, ULONG_PTR head) {
  char msg[1024];
  int off;
  unsigned int self = 0;
  ULONG_PTR first = 0;
  unsigned int n, guard;
  if (head) {
    first = nw_q((const unsigned char *)head);
    self = (first == head);
  }
  off = wsprintfA(msg, "native_window: recobj[%s] list=%08x%08x self=%u", tag,
                  NW_HI32(head), NW_LO32(head), self);
  if (!head || self) {
    debug_log(msg);
    return;
  }
  for (n = 0, guard = 0; guard < 8 && n < 6; ++guard) {
    ULONG_PTR node = first;
    const unsigned char *nd;
    char s[17];
    if (!node || node == head) {
      break;
    }
    nd = (const unsigned char *)node;
    nw_str(nd + 0x10, s, sizeof(s));
    off += wsprintfA(msg + off, " [%u s=%s", n, s);
    off = nw_pairs(msg, off, nw_q(nd + 0x30), nw_q(nd + 0x38), 4);
    off += wsprintfA(msg + off, "]");
    ++n;
    first = nw_q(nd);
  }
  debug_log(msg);
}

static void nw_dump_map(const char *tag, const char *name, ULONG_PTR m) {
  char msg[1024];
  int off;
  ULONG_PTR sent, arr, mask;
  unsigned int b, shown = 0;
  sent = m ? nw_q((const unsigned char *)m + 0x08) : 0;
  arr = m ? nw_q((const unsigned char *)m + 0x18) : 0;
  mask = m ? nw_q((const unsigned char *)m + 0x30) : 0;
  off = wsprintfA(msg, "native_window: recobj[%s] %s=%08x%08x sent=%08x%08x "
                       "arr=%08x%08x mask=%u:",
                  tag, name, NW_HI32(m), NW_LO32(m), NW_HI32(sent),
                  NW_LO32(sent), NW_HI32(arr), NW_LO32(arr),
                  (unsigned int)mask);
  if (!arr) {
    debug_log(msg);
    return;
  }
  for (b = 0; b <= mask && b < 64 && shown < 8; ++b) {
    ULONG_PTR last = nw_q((const unsigned char *)arr + 8u * b);
    ULONG_PTR node = nw_q((const unsigned char *)arr + 8u * (b + 1u));
    unsigned int guard = 0;
    while (node && node != sent && node != last && shown < 8 && guard < 8) {
      const unsigned char *nd = (const unsigned char *)node;
      char s[17];
      nw_str(nd + 0x10, s, sizeof(s));
      off += wsprintfA(msg + off, " [%u %08x%08x s=%s", b, NW_HI32(node),
                       NW_LO32(node), s);
      off = nw_pairs(msg, off, nw_q(nd + 0x30), nw_q(nd + 0x38), 4);
      off += wsprintfA(msg + off, "]");
      ++shown;
      node = nw_q(nd + 0x08);
      ++guard;
    }
  }
  debug_log(msg);
}

static void nw_dump_buckets(const char *tag, ULONG_PTR arr, ULONG_PTR sent,
                            ULONG_PTR mask) {
  char msg[1024];
  int off;
  unsigned int b, shown = 0;
  off = wsprintfA(msg, "native_window: recobj[%s] buckets=%08x%08x "
                       "sent=%08x%08x mask=%u:",
                  tag, NW_HI32(arr), NW_LO32(arr), NW_HI32(sent),
                  NW_LO32(sent), (unsigned int)mask);
  if (!arr) {
    debug_log(msg);
    return;
  }
  for (b = 0; b <= mask && b < 64 && shown < 10; ++b) {
    ULONG_PTR last = nw_q((const unsigned char *)arr + 8u * b);
    ULONG_PTR node = nw_q((const unsigned char *)arr + 8u * (b + 1u));
    unsigned int guard = 0;
    while (node && node != sent && node != last && shown < 10 && guard < 8) {
      const unsigned char *nd = (const unsigned char *)node;
      char s[17];
      nw_str(nd + 0x18, s, sizeof(s));
      off += wsprintfA(msg + off, " [%u k=%u s=%s", b,
                       *(const DWORD *)(nd + 0x10), s);
      off = nw_pairs(msg, off, nw_q(nd + 0x30), nw_q(nd + 0x38), 4);
      off += wsprintfA(msg + off, "]");
      ++shown;
      node = nw_q(nd + 0x08);
      ++guard;
    }
  }
  debug_log(msg);
}

static void dump_record_object(const char *tag) {
  if (!g_layout.record_base_slot) {
    return;
  }
  const unsigned char *image = g_layout.image;
  const unsigned char *obj = image + g_layout.record_base_slot - 0x138u;
  ULONG_PTR gate = nw_q(obj + 0x30);
  ULONG_PTR list = nw_q(obj + 0x28);
  ULONG_PTR m1 = nw_q(obj + 0x20);
  ULONG_PTR m2 = nw_q(obj + 0xF8);
  ULONG_PTR m3 = nw_q(obj + 0xB8);
  ULONG_PTR t0 = nw_q(obj + 0x138);
  ULONG_PTR t1 = nw_q(obj + 0x140);
  ULONG_PTR ap = nw_q(image + 0x648410);
  char msg[640];
  int off;
  char s[17];

  off = wsprintfA(msg, "native_window: recobj[%s]:", tag);
  off += wsprintfA(msg + off,
                   " gate=%08x%08x list=%08x%08x m1=%08x%08x"
                   " v60=%08x%08x/%08x%08x sent=%08x%08x bk=%08x%08x"
                   " am=%u m3=%08x%08x s3=%08x%08x m2=%08x%08x"
                   " sv=%08x%08x tbl=%08x%08x/%08x%08x v150=%08x%08x",
                   NW_HI32(gate), NW_LO32(gate), NW_HI32(list), NW_LO32(list),
                   NW_HI32(m1), NW_LO32(m1), NW_HI32(nw_q(obj + 0x60)),
                   NW_LO32(nw_q(obj + 0x60)), NW_HI32(nw_q(obj + 0x68)),
                   NW_LO32(nw_q(obj + 0x68)), NW_HI32(nw_q(obj + 0x80)),
                   NW_LO32(nw_q(obj + 0x80)), NW_HI32(nw_q(obj + 0x90)),
                   NW_LO32(nw_q(obj + 0x90)),
                   (unsigned int)nw_q(obj + 0xA8), NW_HI32(m3), NW_LO32(m3),
                   NW_HI32(nw_q(obj + 0xC0)), NW_LO32(nw_q(obj + 0xC0)),
                   NW_HI32(m2), NW_LO32(m2), NW_HI32(nw_q(obj + 0x100)),
                   NW_LO32(nw_q(obj + 0x100)), NW_HI32(t0), NW_LO32(t0),
                   NW_HI32(t1), NW_LO32(t1), NW_HI32(nw_q(obj + 0x150)),
                   NW_LO32(nw_q(obj + 0x150)));
  debug_log(msg);

  nw_str(obj, s, sizeof(s));
  wsprintfA(msg, "native_window: recobj[%s] obj s=\"%s\" l=%u c=%u", tag, s,
            (unsigned int)nw_q(obj + 0x10), (unsigned int)nw_q(obj + 0x18));
  debug_log(msg);

  nw_dump_list(tag, list);
  /*
   * The maps are inlined in the object (bases obj+0x20/+0xF8/+0xB8), not
   * pointed to by their first field; nw_dump_map reads sentinel/array/mask
   * at +0x08/+0x18/+0x30 *from the base*.  Passing nw_q(obj+0x20) (the map's
   * first field) treated an inlined map as a pointer and printed garbage.
   */
  nw_dump_map(tag, "m1", (ULONG_PTR)obj + 0x20);
  nw_dump_map(tag, "m2", (ULONG_PTR)obj + 0xF8);
  nw_dump_map(tag, "m3", (ULONG_PTR)obj + 0xB8);
  nw_dump_buckets(tag, nw_q(obj + 0x90), nw_q(obj + 0x80), nw_q(obj + 0xA8));

  if (ap) {
    const unsigned char *a = (const unsigned char *)ap;
    ULONG_PTR b = nw_q(a + 0x20);
    ULONG_PTR e = nw_q(a + 0x28);
    ULONG_PTR p = b;
    off = wsprintfA(msg, "native_window: recobj[%s] apply=%08x%08x "
                         "v=%08x%08x/%08x%08x n=%u:",
                    tag, NW_HI32(ap), NW_LO32(ap), NW_HI32(b), NW_LO32(b),
                    NW_HI32(e), NW_LO32(e),
                    (e > b) ? (unsigned int)((e - b) / 8) : 0u);
    while (p + 8 <= e && off < 400) {
      off += wsprintfA(msg + off, " %08x%08x", NW_HI32(nw_q((const unsigned char *)p)),
                       NW_LO32(nw_q((const unsigned char *)p)));
      p += 8;
    }
    debug_log(msg);
  }

  {
    ULONG_PTR l = nw_q(image + 0x647308);
    if (l) {
      ULONG_PTR f = nw_q((const unsigned char *)l);
      off = wsprintfA(msg, "native_window: recobj[%s] l308=%08x%08x f=%08x%08x",
                      tag, NW_HI32(l), NW_LO32(l), NW_HI32(f), NW_LO32(f));
      if (f) {
        const unsigned char *nd = (const unsigned char *)f;
        unsigned int i;
        for (i = 0; i < 6; ++i) {
          off += wsprintfA(msg + off, " %08x%08x",
                           NW_HI32(nw_q(nd + 8u * i)),
                           NW_LO32(nw_q(nd + 8u * i)));
        }
      }
      debug_log(msg);
    }
  }
}

/* Compact one-line summary for the 5 s log; a change triggers a full dump. */
static void recobj_summary(char *out) {
  if (!g_layout.record_base_slot) {
    wsprintfA(out, "native_window: recobj n/a");
    return;
  }
  const unsigned char *obj =
      g_layout.image + g_layout.record_base_slot - 0x138u;
  ULONG_PTR gate = nw_q(obj + 0x30);
  ULONG_PTR head = nw_q(obj + 0x28);
  unsigned int self = 0;
  if (head) {
    self = (nw_q((const unsigned char *)head) == head);
  }
  wsprintfA(out,
            "native_window: recobj g=%08x%08x h=%08x%08x self=%u"
            " m1=%08x%08x m2=%08x%08x m3=%08x%08x"
            " t=%08x%08x..%08x%08x a=%08x%08x",
            NW_HI32(gate), NW_LO32(gate), NW_HI32(head), NW_LO32(head), self,
            NW_HI32(nw_q(obj + 0x20)), NW_LO32(nw_q(obj + 0x20)),
            NW_HI32(nw_q(obj + 0xF8)), NW_LO32(nw_q(obj + 0xF8)),
            NW_HI32(nw_q(obj + 0xB8)), NW_LO32(nw_q(obj + 0xB8)),
            NW_HI32(nw_q(obj + 0x138)), NW_LO32(nw_q(obj + 0x138)),
            NW_HI32(nw_q(obj + 0x140)), NW_LO32(nw_q(obj + 0x140)),
            NW_HI32(nw_q(g_layout.image + 0x648410)),
            NW_LO32(nw_q(g_layout.image + 0x648410)));
}

/*
 * Record-table cross-check: re-announce the disconnect at the level WE's own
 * record machinery lives at.  WE is a Windows app; when KWin drops an output,
 * the bridge must make WE *see* the unplug, and the per-window record table
 * (stride 0x28, type DWORD 4 at +0x24) is where that visibility is decided.
 * A record carries a 4-byte value at +0x20 (believed to be the record's
 * monitor index) and a qword at +0x10 (believed to be the record's HMONITOR).
 *
 * The physical-unplug re-base defeats the dead-monitor pass on its own: KWin
 * drops the output, Wine re-bases the surviving window, and the survivor never
 * exactly matches a state screen, so the dead set is empty and the detector's
 * focus write freezes on the record whose HMONITOR left the monitor map.  The
 * ghost record then evaluates as unfocused forever and its wallpaper keeps
 * playing.  So the walk is gated on nothing but a valid table, and a record is
 * an orphan when EITHER:
 *
 *   - its index names a truly-dead monitor (the generalized dead-monitor
 *     case), or
 *   - its HMONITOR is no longer enumerated — as far as WE is concerned that
 *     monitor was unplugged, exactly as it was.
 *
 * Both actuations are OR-only (never clear); the index must be below
 * MAX_TRACKED_MONITORS to own a focus bit, and the HMONITOR test only runs
 * while the enumeration list is non-empty, so a confused bridge can only
 * over-mute, never under-mute.  The one-shot table dump logs index, type and
 * HMONITOR per record so the +0x10/+0x20 assumptions stay verifiable against
 * the topology log's handle list.
 */
static unsigned int repair_record_focus(unsigned int dead) {
  if (!g_layout.record_base_slot || !g_layout.record_end_slot) {
    return 0;
  }
  const unsigned char *image = g_layout.image;
  const unsigned char *table =
      *(const unsigned char *const *)(image + g_layout.record_base_slot);
  const unsigned char *end =
      *(const unsigned char *const *)(image + g_layout.record_end_slot);
  /* The table is lazily populated by the evaluator; log each state once —
   * the raw (un)populated slot values, or the resolved records.  The object
   * dump runs on the first call and again when the table first resolves, so
   * the container state is captured both at birth and once records exist. */
  static BOOL record_invalid_logged;
  static BOOL record_dump_logged;
  static BOOL record_obj_dumped;
  static BOOL record_tbl_null = TRUE;
  if (!record_obj_dumped) {
    record_obj_dumped = TRUE;
    dump_record_object("boot");
  }
  if (!table || !end || end <= table) {
    record_tbl_null = TRUE;
    if (!record_invalid_logged) {
      record_invalid_logged = TRUE;
      char msg[160];
      wsprintfA(msg,
                "native_window: record table invalid table=%08x%08x "
                "end=%08x%08x",
                (unsigned int)((ULONG_PTR)table >> 32),
                (unsigned int)(ULONG_PTR)table,
                (unsigned int)((ULONG_PTR)end >> 32),
                (unsigned int)(ULONG_PTR)end);
      debug_log(msg);
    }
    return 0;
  }
  if (record_tbl_null) {
    record_tbl_null = FALSE;
    dump_record_object("tbl");
  }

  if (!record_dump_logged) {
    record_dump_logged = TRUE;
    char msg[256];
    int off = wsprintfA(msg, "native_window: record table:");
    const unsigned char *rec = table;
    unsigned int shown = 0;
    while (rec + 0x28 <= end && shown < 6 && off < 190) {
      ULONG_PTR hmon = *(const ULONG_PTR *)(rec + 0x10);
      off += wsprintfA(msg + off, " [%u t=%u i=%u h=%08x%08x]", shown,
                       *(const DWORD *)(rec + 0x24),
                       *(const DWORD *)(rec + 0x20),
                       (unsigned int)(hmon >> 32),
                       (unsigned int)(hmon & 0xffffffffu));
      ++shown;
    }
    debug_log(msg);
  }

  unsigned int repair = 0;
  const unsigned char *rec = table;
  while (rec + 0x28 <= end) {
    if (*(const DWORD *)(rec + 0x24) == 4) {
      DWORD index = *(const DWORD *)(rec + 0x20);
      if (index < MAX_TRACKED_MONITORS) {
        unsigned int bit = 1u << index;
        repair |= dead & bit;
        if (g_monitor_count > 0) {
          ULONG_PTR hmon = *(const ULONG_PTR *)(rec + 0x10);
          if (hmon != 0 && !monitor_handle_in_list(hmon)) {
            repair |= bit;
          }
        }
      }
    }
    rec += 0x28;
  }
  return repair;
}

/*
 * WE's playback evaluator reads the masks and globals immediately after the
 * hooked detector returns.  Injecting here means WE's own settings still
 * choose the action, and its own Win32 detections are preserved with OR.
 */
static void inject_native_playback_state(void) {
  /*
   * The poll thread's masks_from_state() already translates the state
   * screens onto Wine monitor indices — exact match plus the overlap
   * fallback — and ORs dead monitors into the focus mask, so the masks
   * are Wine-indexed by the time they get here and are OR'd as-is.
   */
  /*
   * A monitor came back after a hot-unplug (armed by the relay's topology
   * publish).  The evaluator's record-apply is gated on the computed play
   * byte *changing* against the last-applied one — and it does not change:
   * the rules are the same as before the unplug.  Poison the last-applied
   * dword with the rule-lookup miss sentinel (-1) so the gate sees a change
   * and re-applies the record once, releasing WE's monitor-removal pause.
   * Consumed inside the detector hook, which runs before the evaluator's
   * record-apply section reads the dword in the same pass.
   */
  if (InterlockedExchange((volatile LONG *)&g_reapply_needed, 0) &&
      g_last_record_addr) {
    *g_last_record_addr = -1;
    debug_log("native_window: re-apply forced (monitor count increased)");
  }

  unsigned int focus = g_focus_mask;
  if (focus && g_focus_addr) {
    *g_focus_addr |= focus;
  }

  /*
   * Repair after the real detector so its (possibly frozen) focus write is
   * already in place; OR-only on top of it, never clears.
   */
  if (g_state_snapshot.valid && g_state_snapshot.screen_count > 0 &&
      g_focus_addr) {
    unsigned int matched;
    unsigned int dead = truly_dead_monitors(&g_state_snapshot, &matched);
    unsigned int rec = repair_record_focus(dead);
    unsigned int off = g_screen_off
                           ? screen_off_monitors(&g_state_snapshot, matched)
                           : 0u;
    unsigned int repair = dead | rec | off;
    /*
     * The detector keeps reporting the powered-off output's persistent
     * WASAPI session, so the shared focus+audio dword keeps its bit and the
     * wallpaper keeps playing.  Clear the off monitors' detector bits —
     * keeping every bit the focus/repair passes re-OR in — then re-OR the
     * off bits so the focus gate mutes them.  The clear must precede the OR
     * or it would drop the bits just set.  Runs inside the detector hook,
     * after real_detect_callback's (whole-dword) write and before the eval
     * reads the dword, so it is race-free per detector call.
     */
    if (off) {
      unsigned int keep = focus | dead | rec;
      *g_focus_addr &= ~(off & ~keep);
    }
    if (repair) {
      *g_focus_addr |= repair;
    }
    g_screen_off_monitors = off;
    g_repair_mask = repair;
    g_record_repair = rec;
  } else {
    g_screen_off_monitors = 0;
  }

  unsigned int audio = g_audio_active;
  if (audio) {
    /* Gate enables the evaluator's audio block; cached is the "playing" result. */
    if (g_audio_gate_addr) {
      *g_audio_gate_addr = 1;
    }
    if (g_audio_cached_addr) {
      *g_audio_cached_addr = 1;
    }
  } else if (g_prev_audio_active) {
    /* Only clear the cached result we forced; leave gate to WE. */
    if (g_audio_cached_addr) {
      *g_audio_cached_addr = 0;
    }
  }
  g_prev_audio_active = audio;

  unsigned int screen_off = g_screen_off;
  if (screen_off && g_system_flags_addr) {
    *g_system_flags_addr |= SYSTEM_FLAG_SCREEN_OFF;
  } else if (g_prev_screen_off && g_system_flags_addr) {
    /* Only clear a transition we previously injected. */
    *g_system_flags_addr &= ~SYSTEM_FLAG_SCREEN_OFF;
  }
  g_prev_screen_off = screen_off;
}

static void WINAPI fake_detect_callback(void *state) {
  if (real_detect_callback) {
    real_detect_callback(state);
  }

  g_hook_calls++;
  inject_native_playback_state();

  unsigned int fs = g_fullscreen_mask;
  unsigned int mx = g_maximized_mask;
  if (!fs && !mx) {
    return;
  }

  /* OR after the original has reset/recomputed the masks. */
  if (fs && g_fullscreen_addr) {
    *g_fullscreen_addr |= fs;
  }
  if (mx && g_maximized_addr) {
    *g_maximized_addr |= mx;
  }
}

/*
 * Preserve WE's own WASAPI detection (and debounce/state machine), then force
 * the result when native PipeWire/portal audio is active.  The helper is also
 * the call-path source of truth (it returns al), so setting only the cached
 * byte is not enough.
 */
static unsigned long long WINAPI fake_audio_detect(void *obj, void *app) {
  unsigned long long detected = 0;
  if (real_audio_detect) {
    detected = real_audio_detect(obj, app);
  }
  if (g_audio_active) {
    if (g_audio_cached_addr) {
      *g_audio_cached_addr = 1;
    }
    return 1;
  }
  return detected;
}

static UINT_PTR WINAPI fake_set_timer(HWND hWnd, UINT_PTR nIDEvent,
                                      UINT uElapse, void *lpTimerFunc) {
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

void install_native_window_hook(void) {
  if (!running_as_wallpaper64()) {
    return;
  }

  if (!nw_discover(&g_layout)) {
    debug_log("native_window: semantic layout discovery failed (WE update?)");
    return;
  }
  const nw_layout *layout = &g_layout;

  char msg[384];
  wsprintfA(msg,
            "native_window: discovered detector=0x%x state=0x%x "
            "masks=0x%x audio_gate=0x%x audio_cached=0x%x audio_helper=0x%x "
            "sysflags=0x%x records=0x%x/0x%x last_rec=0x%x",
            layout->detector_rva, layout->state_base, layout->mask_base,
            layout->audio_gate, layout->audio_cached, layout->audio_helper,
            layout->sys_flags, layout->record_base_slot,
            layout->record_end_slot, layout->last_record);
  debug_log(msg);

  const unsigned char *base = layout->image;
  if (layout->mask_base) {
    g_focus_addr = (unsigned int *)(base + layout->mask_base);
    g_maximized_addr = (unsigned int *)(base + layout->mask_base + 4);
    g_fullscreen_addr = (unsigned int *)(base + layout->mask_base + 8);
  }
  if (layout->audio_gate) {
    g_audio_gate_addr = (unsigned char *)(base + layout->audio_gate);
  }
  if (layout->audio_cached) {
    g_audio_cached_addr = (unsigned char *)(base + layout->audio_cached);
  }
  if (layout->sys_flags) {
    g_system_flags_addr = (unsigned int *)(base + layout->sys_flags);
  }
  if (layout->last_record) {
    g_last_record_addr = (int *)(base + layout->last_record);
  }

  unsigned char *fn = (unsigned char *)base + layout->detector_rva;
  snare_inline_t hook = snare_inline_new(fn, (void *)fake_detect_callback);
  if (!hook) {
    debug_log("native_window: snare_inline_new failed");
    return;
  }

  if (snare_inline_install(hook) != 0) {
    debug_log("native_window: snare_inline_install failed");
    snare_inline_free(hook);
    return;
  }

  real_detect_callback = (detect_callback_t)snare_inline_get_trampoline(hook);
  if (!real_detect_callback) {
    debug_log("native_window: no trampoline, removing hook");
    snare_inline_remove(hook);
    return;
  }

  wsprintfA(msg, "native_window: hooked detector at %p (base %p)", (void *)fn,
            (void *)base);
  debug_log(msg);

  if (layout->audio_helper) {
    unsigned char *afn = (unsigned char *)base + layout->audio_helper;
    snare_inline_t ah = snare_inline_new(afn, (void *)fake_audio_detect);
    if (ah && snare_inline_install(ah) == 0) {
      real_audio_detect = (audio_detect_t)snare_inline_get_trampoline(ah);
      if (real_audio_detect) {
        g_audio_detect_hook = ah;
        wsprintfA(msg, "native_window: hooked audio helper at %p", (void *)afn);
        debug_log(msg);
      } else {
        snare_inline_remove(ah);
        snare_inline_free(ah);
        debug_log("native_window: no audio helper trampoline, skipping");
      }
    } else {
      if (ah) {
        snare_inline_free(ah);
      }
      debug_log("native_window: audio helper hook failed (audio may not work)");
    }
  } else if (layout->audio_gate || layout->audio_cached) {
    debug_log("native_window: audio helper not found (gate/cached only)");
  }

  install_window_update_timer_hook();
  install_display_relay_hooks();

  HANDLE thread = CreateThread(NULL, 0, state_poll_thread, NULL, 0, NULL);
  if (thread) {
    CloseHandle(thread);
  } else {
    debug_log("native_window: failed to start state poll thread");
  }
}
