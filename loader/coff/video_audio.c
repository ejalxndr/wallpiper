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

#include "video_audio.h"
#include "imports.h"
#include "libc.h"
#include "pe_iat.h"
#include "util.h"

typedef HRESULT(WINAPI *MFCreateAudioRendererActivate_t)(void **activate);
typedef HRESULT(WINAPI *CoInitializeEx_t)(LPVOID reserved, DWORD flags);
typedef HRESULT(WINAPI *CoCreateInstance_t)(const GUID *clsid, LPVOID outer,
                                            DWORD context, const GUID *iid,
                                            LPVOID *out);
typedef DWORD(WINAPI *GetFileAttributesW_t)(LPCWSTR path);

#define WP_CLSCTX_INPROC_SERVER 1
#define WP_COINIT_MULTITHREADED 0
#define WP_eRender 0
#define WP_eMultimedia 1 /* the audio renderer's default role */

static const GUID MF_AUDIO_RENDERER_ATTRIBUTE_SESSION_ID_ = {
    0xede4b5e3,
    0xf805,
    0x4d6c,
    {0x99, 0xb3, 0xdb, 0x01, 0xbf, 0x95, 0xdf, 0xab}};
static const GUID CLSID_MMDeviceEnumerator_ = {
    0xbcde0395,
    0xe52f,
    0x467c,
    {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID IID_IMMDeviceEnumerator_ = {
    0xa95664d2,
    0x9614,
    0x4f35,
    {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID IID_IAudioSessionManager_ = {
    0xbfa971f1,
    0x4d5e,
    0x40bb,
    {0x93, 0x5e, 0x96, 0x70, 0x39, 0xbf, 0xbe, 0xe4}};
/* the audio session wallpiper puts video audio renderers in */
static const GUID WP_VIDEO_AUDIO_SESSION = {
    0x0dd9cb41,
    0xbc4e,
    0x4466,
    {0xad, 0xad, 0x0d, 0xe4, 0x21, 0x5a, 0xe3, 0x4e}};

/* COM calls by vtable slot */
#define VTBL(obj) (*(void ***)(obj))
typedef ULONG(WINAPI *Release_t)(void *self);
/* IMFAttributes::SetGUID */
typedef HRESULT(WINAPI *SetGUID_t)(void *self, const GUID *key,
                                   const GUID *value);
#define SLOT_SETGUID 24
/* IMMDeviceEnumerator::GetDefaultAudioEndpoint */
typedef HRESULT(WINAPI *GetDefaultAudioEndpoint_t)(void *self, int flow,
                                                   int role, void **device);
#define SLOT_GETDEFAULTAUDIOENDPOINT 4
/* IMMDevice::Activate */
typedef HRESULT(WINAPI *Activate_t)(void *self, const GUID *iid, DWORD context,
                                    void *params, void **out);
#define SLOT_ACTIVATE 3
/* IAudioSessionManager::GetSimpleAudioVolume */
typedef HRESULT(WINAPI *GetSimpleAudioVolume_t)(void *self, const GUID *session,
                                                DWORD flags, void **volume);
#define SLOT_GETSIMPLEAUDIOVOLUME 4
/* ISimpleAudioVolume::SetMute */
typedef HRESULT(WINAPI *SetMute_t)(void *self, BOOL mute, const GUID *context);
#define SLOT_SETMUTE 5

static void com_release(void *obj) {
  if (obj) {
    ((Release_t)VTBL(obj)[2])(obj);
  }
}

static MFCreateAudioRendererActivate_t real_MFCreateAudioRendererActivate;
static CoInitializeEx_t p_CoInitializeEx;
static CoCreateInstance_t p_CoCreateInstance;
static GetFileAttributesW_t p_GetFileAttributesW;

static WCHAR g_flag_path[MAX_PATH];
/* set by the hook when a renderer was created; cleared by the worker once
 * the session's mute state is applied */
static volatile LONG g_dirty;
static volatile LONG g_worker_started;

static BOOL native_video_active(void) {
  return p_GetFileAttributesW(g_flag_path) != INVALID_FILE_ATTRIBUTES;
}

/* applies `mute` to wallpiper's session on the default output device, which
 * is where the renderers play; the device is returned (referenced) so
 * changes of the default device can be detected */
static BOOL apply_mute(void *enumerator, BOOL mute, void **out_device) {
  void *device = NULL;
  void *manager = NULL;
  void *volume = NULL;
  BOOL ok = FALSE;
  *out_device = NULL;

  if (((GetDefaultAudioEndpoint_t)VTBL(
          enumerator)[SLOT_GETDEFAULTAUDIOENDPOINT])(
          enumerator, WP_eRender, WP_eMultimedia, &device) < 0) {
    return FALSE;
  }
  if (((Activate_t)VTBL(device)[SLOT_ACTIVATE])(
          device, &IID_IAudioSessionManager_, WP_CLSCTX_INPROC_SERVER, NULL,
          &manager) >= 0 &&
      ((GetSimpleAudioVolume_t)VTBL(manager)[SLOT_GETSIMPLEAUDIOVOLUME])(
          manager, &WP_VIDEO_AUDIO_SESSION, 0, &volume) >= 0) {
    ok = ((SetMute_t)VTBL(volume)[SLOT_SETMUTE])(volume, mute, NULL) >= 0;
  }
  com_release(volume);
  com_release(manager);
  *out_device = device;
  return ok;
}

static DWORD WINAPI worker_thread(LPVOID param) {
  (void)param;
  p_CoInitializeEx(NULL, WP_COINIT_MULTITHREADED);
  void *enumerator = NULL;
  if (p_CoCreateInstance(&CLSID_MMDeviceEnumerator_, NULL,
                         WP_CLSCTX_INPROC_SERVER, &IID_IMMDeviceEnumerator_,
                         &enumerator) < 0) {
    debug_log("video_audio: no MMDeviceEnumerator");
    InterlockedExchange(&g_dirty, 0);
    return 0;
  }

  void *applied_device = NULL;
  BOOL applied_mute = FALSE;
  BOOL have_applied = FALSE;
  for (unsigned tick = 0;; tick++) {
    BOOL mute = native_video_active();
    BOOL dirty = InterlockedExchange(&g_dirty, 0) != 0;
    /* the session belongs to a device: follow default device changes */
    if (dirty || !have_applied || mute != applied_mute || tick % 20 == 0) {
      void *device = NULL;
      BOOL ok = apply_mute(enumerator, mute, &device);
      if (ok &&
          (!have_applied || mute != applied_mute || device != applied_device)) {
        debug_log(mute ? "video_audio: video audio muted (played natively)"
                       : "video_audio: video audio unmuted");
      }
      com_release(applied_device);
      applied_device = device;
      applied_mute = mute;
      have_applied = ok;
    }
    Sleep(250);
  }
  return 0;
}

static HRESULT WINAPI fake_MFCreateAudioRendererActivate(void **activate) {
  if (!real_MFCreateAudioRendererActivate) {
    HMODULE mf = LoadLibraryW(L"mf.dll");
    real_MFCreateAudioRendererActivate =
        mf ? (MFCreateAudioRendererActivate_t)(void *)GetProcAddress(
                 mf, "MFCreateAudioRendererActivate")
           : NULL;
    if (!real_MFCreateAudioRendererActivate) {
      return (HRESULT)0x8007007F; /* ERROR_PROC_NOT_FOUND */
    }
  }

  HRESULT hr = real_MFCreateAudioRendererActivate(activate);
  if (hr < 0 || !activate || !*activate) {
    return hr;
  }
  ((SetGUID_t)VTBL(*activate)[SLOT_SETGUID])(
      *activate, &MF_AUDIO_RENDERER_ATTRIBUTE_SESSION_ID_,
      &WP_VIDEO_AUDIO_SESSION);

  /* make sure the session is muted (or not) before the renderer starts */
  InterlockedExchange(&g_dirty, 1);
  if (InterlockedCompareExchange(&g_worker_started, 1, 0) == 0) {
    HANDLE thread = CreateThread(NULL, 0, worker_thread, NULL, 0, NULL);
    if (thread) {
      CloseHandle(thread);
    } else {
      InterlockedExchange(&g_dirty, 0);
    }
  }
  for (int waited = 0; g_dirty && waited < 2000; waited += 10) {
    Sleep(10);
  }
  return hr;
}

void install_video_audio_hooks(void) {
  if (!get_env_path(L"WALLPIPER_NATIVE_VIDEO_FLAG", g_flag_path, MAX_PATH)) {
    return;
  }
  HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
  p_GetFileAttributesW =
      (GetFileAttributesW_t)(void *)GetProcAddress(k32, "GetFileAttributesW");
  HMODULE ole32 = LoadLibraryW(L"ole32.dll");
  p_CoInitializeEx =
      ole32 ? (CoInitializeEx_t)(void *)GetProcAddress(ole32, "CoInitializeEx")
            : NULL;
  p_CoCreateInstance = ole32 ? (CoCreateInstance_t)(void *)GetProcAddress(
                                   ole32, "CoCreateInstance")
                             : NULL;
  if (!p_GetFileAttributesW || !p_CoInitializeEx || !p_CoCreateInstance) {
    debug_log("video_audio: missing imports");
    return;
  }

  /* Wallpaper Engine delay-loads mf.dll */
  HMODULE exe = GetModuleHandleW(NULL);
  FARPROC replacement = (FARPROC)(void *)fake_MFCreateAudioRendererActivate;
  BOOL hooked = patch_delay_iat(exe, "MF.dll", "MFCreateAudioRendererActivate",
                                replacement) != NULL;
  FARPROC original =
      patch_iat(exe, "MF.dll", "MFCreateAudioRendererActivate", replacement);
  if (original) {
    real_MFCreateAudioRendererActivate =
        (MFCreateAudioRendererActivate_t)(void *)original;
    hooked = TRUE;
  }
  debug_log(hooked ? "video_audio: installed"
                   : "video_audio: MFCreateAudioRendererActivate not imported");
}
