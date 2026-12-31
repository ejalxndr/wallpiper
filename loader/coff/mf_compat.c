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

/*
 * Media Foundation compatibility shims for scene wallpapers with embedded video
 * textures under Wine/Proton:
 *
 * 1. Wine's mfplat resolver probes byte streams at fixed offsets without
 *    checking IMFByteStream::GetLength(). Wallpaper Engine's custom
 *    IMFByteStream::Read computes min(pos + cb, len) - pos as unsigned 32-bit
 *    without checking pos >= len, underflowing to ~4 GB and smashing the stack
 *    when Wine probes past EOF. Wrapping the byte stream to clamp Read /
 *    BeginRead at EOF prevents the stack buffer overflow.
 *
 * 2. Wallpaper Engine wraps the IMFMediaSource returned by IMFSourceResolver
 *    and unconditionally queries IID_IMFMediaSourceEx on it without checking
 *    for E_NOINTERFACE. Wine's IMFMediaSource does not implement
 *    IMFMediaSourceEx, leaving Wallpaper Engine's inner pointer NULL and
 *    crashing inside mfmediaengine.dll when CreatePresentationDescriptor is
 *    called. Wrapping the returned IMFMediaSource in an IMFMediaSourceEx proxy
 *    keeps all IMFMediaSource calls working cleanly.
 *
 * 3. Wine's IMFMediaSession matches MENewStream / MEUpdatedStream events to
 *    topology source nodes by raw pointer comparison against
 *    IMFMediaStream::GetMediaSource(). Because Wallpaper Engine wraps the
 *    resolved IMFMediaSource in its own outer IMFMediaSource, Wine's inner
 *    IMFMediaStream::GetMediaSource() returns the inner source pointer instead
 *    of the outer pointer stored in the topology node, leaving the stream
 *    unattached and playback frozen at t=0. Intercepting MENewStream /
 *    MEUpdatedStream in our source proxy and wrapping the stream so
 *    GetMediaSource() returns the outer IMFMediaSource pointer (captured from
 *    BeginGetEvent's state parameter) lets Wine attach and play the stream.
 *
 * 4. On loop wraparound or seek, Wine's mfmediaengine resets its video frame
 *    sink (clearing the current sample to NULL) and emits
 *    MF_MEDIA_ENGINE_EVENT_SEEKING before the first frame of the new loop has
 *    decoded. If Wallpaper Engine calls TransferVideoFrame in that window,
 *    Wine's empty-sample fallback blits an uninitialized zero-alpha texture
 *    over the destination texture, flashing the scene clear color for ~100 ms.
 *    Wrapping IMFMediaEngineClassFactory / IMFMediaEngineNotify /
 *    IMFMediaEngineEx to skip TransferVideoFrame between SEEKING/ENDED and the
 *    next S_OK OnVideoStreamTick preserves the previous decoded frame across
 *    the loop boundary for a seamless transition.
 */

#include "mf_compat.h"
#include "imports.h"
#include "libc.h"
#include "pe_iat.h"
#include "util.h"

#define VTBL(obj) (*(void ***)(obj))
#define WP_S_OK ((HRESULT)0x00000000)
#define WP_E_NOINTERFACE ((HRESULT)0x80004002)
#define WP_E_NOTIMPL ((HRESULT)0x80004001)
#define WP_E_POINTER ((HRESULT)0x80004003)
#define WP_E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define WP_MF_OBJECT_MEDIASOURCE 0
#define WP_ME_NEW_STREAM 205
#define WP_ME_UPDATED_STREAM 206
#define WP_VT_UNKNOWN 13
#define WP_MF_MEDIA_ENGINE_EVENT_SEEKING 16
#define WP_MF_MEDIA_ENGINE_EVENT_ENDED 19

typedef struct {
  WORD vt;
  WORD wReserved1;
  WORD wReserved2;
  WORD wReserved3;
  void *punkVal;
  void *pad;
} wp_propvariant_t;

static const GUID WP_IID_IUnknown = {
    0x00000000,
    0x0000,
    0x0000,
    {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID WP_IID_IMFByteStream = {
    0xad4c1b00,
    0x4bf7,
    0x422f,
    {0x91, 0x75, 0x75, 0x66, 0x93, 0xd9, 0x13, 0x0d}};
static const GUID WP_IID_IMFSourceResolver = {
    0xfbe5a32d,
    0xa497,
    0x4b61,
    {0xbb, 0x85, 0x97, 0xb1, 0xa8, 0x48, 0xa6, 0xe3}};
static const GUID WP_IID_IMFMediaEventGenerator = {
    0x2cd0bd52,
    0xbcd5,
    0x4b89,
    {0xb6, 0x2c, 0xea, 0xdc, 0x0c, 0x03, 0x1e, 0x7d}};
static const GUID WP_IID_IMFMediaSource = {
    0x279a808d,
    0xaec7,
    0x40c8,
    {0x9c, 0x6b, 0xa6, 0xb4, 0x92, 0xc7, 0x8a, 0x66}};
static const GUID WP_IID_IMFMediaSourceEx = {
    0x3c9b2eb9,
    0x86d5,
    0x4514,
    {0xa3, 0x94, 0xf5, 0x66, 0x64, 0xf9, 0xf0, 0xd8}};
static const GUID WP_IID_IMFMediaStream = {
    0xd182108f,
    0x4ec6,
    0x443f,
    {0xaa, 0x42, 0xa7, 0x11, 0x06, 0xec, 0x82, 0x5f}};
static const GUID WP_CLSID_MFMediaEngineClassFactory = {
    0xb44392da,
    0x499b,
    0x446b,
    {0xa4, 0xcb, 0x00, 0x5f, 0xea, 0xd0, 0xe6, 0xd5}};
static const GUID WP_IID_IMFMediaEngineClassFactory = {
    0x4d645ace,
    0x26aa,
    0x4688,
    {0x9b, 0xe1, 0xdf, 0x35, 0x16, 0x99, 0x0b, 0x93}};
static const GUID WP_IID_IMFMediaEngine = {
    0x98a1b0bb,
    0x03eb,
    0x4935,
    {0xae, 0x7c, 0x93, 0xc1, 0xfa, 0x0e, 0x1c, 0x93}};
static const GUID WP_IID_IMFMediaEngineEx = {
    0x83015ead,
    0xb1e6,
    0x40d0,
    {0xa9, 0x8a, 0x37, 0x14, 0x5f, 0xfe, 0x1a, 0xd1}};
static const GUID WP_IID_IMFMediaEngineNotify = {
    0xfee7c112,
    0xe776,
    0x42b5,
    {0x9b, 0xbf, 0x00, 0x48, 0x52, 0x4e, 0x2b, 0xd5}};
static const GUID WP_MF_MEDIA_ENGINE_CALLBACK = {
    0xc60381b8,
    0x83a4,
    0x41f8,
    {0xa3, 0xd0, 0xde, 0x05, 0x07, 0x68, 0x49, 0xa9}};

static BOOL guid_eq(const GUID *a, const GUID *b) {
  return a && b && memcmp(a, b, sizeof(GUID)) == 0;
}

static LONG ref_add(volatile LONG *target, LONG delta) {
  for (;;) {
    LONG cur = *target;
    LONG next = cur + delta;
    if (InterlockedCompareExchange(target, next, cur) == cur) {
      return next;
    }
  }
}

typedef HRESULT(WINAPI *QI_t)(void *self, const GUID *riid, void **ppv);
typedef ULONG(WINAPI *AddRef_t)(void *self);
typedef ULONG(WINAPI *Release_t)(void *self);

/* --- IMFByteStream proxy --- */

typedef HRESULT(WINAPI *BS_GetCaps_t)(void *, DWORD *);
typedef HRESULT(WINAPI *BS_GetLength_t)(void *, ULONGLONG *);
typedef HRESULT(WINAPI *BS_SetLength_t)(void *, ULONGLONG);
typedef HRESULT(WINAPI *BS_GetPos_t)(void *, ULONGLONG *);
typedef HRESULT(WINAPI *BS_SetPos_t)(void *, ULONGLONG);
typedef HRESULT(WINAPI *BS_IsEOS_t)(void *, BOOL *);
typedef HRESULT(WINAPI *BS_Read_t)(void *, BYTE *, ULONG, ULONG *);
typedef HRESULT(WINAPI *BS_BeginRead_t)(void *, BYTE *, ULONG, void *, void *);
typedef HRESULT(WINAPI *BS_EndRead_t)(void *, void *, ULONG *);
typedef HRESULT(WINAPI *BS_Write_t)(void *, const BYTE *, ULONG, ULONG *);
typedef HRESULT(WINAPI *BS_BeginWrite_t)(void *, const BYTE *, ULONG, void *,
                                         void *);
typedef HRESULT(WINAPI *BS_EndWrite_t)(void *, void *, ULONG *);
typedef HRESULT(WINAPI *BS_Seek_t)(void *, int, LONGLONG, DWORD, ULONGLONG *);
typedef HRESULT(WINAPI *BS_Flush_t)(void *);
typedef HRESULT(WINAPI *BS_Close_t)(void *);

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner;
} wp_bytestream_proxy_t;

static ULONG WINAPI bs_AddRef(void *self) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI bs_Release(void *self) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
    if (p->inner) {
      ((Release_t)VTBL(p->inner)[2])(p->inner);
    }
    free(p);
  }
  return (ULONG)rc;
}

static HRESULT WINAPI bs_QueryInterface(void *self, const GUID *riid,
                                        void **ppv) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  if (!ppv) {
    return WP_E_POINTER;
  }
  if (guid_eq(riid, &WP_IID_IUnknown) || guid_eq(riid, &WP_IID_IMFByteStream)) {
    *ppv = self;
    bs_AddRef(self);
    return WP_S_OK;
  }
  return ((QI_t)VTBL(p->inner)[0])(p->inner, riid, ppv);
}

static HRESULT WINAPI bs_GetCapabilities(void *self, DWORD *caps) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_GetCaps_t)VTBL(p->inner)[3])(p->inner, caps);
}

static HRESULT WINAPI bs_GetLength(void *self, ULONGLONG *len) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_GetLength_t)VTBL(p->inner)[4])(p->inner, len);
}

static HRESULT WINAPI bs_SetLength(void *self, ULONGLONG len) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_SetLength_t)VTBL(p->inner)[5])(p->inner, len);
}

static HRESULT WINAPI bs_GetCurrentPosition(void *self, ULONGLONG *pos) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_GetPos_t)VTBL(p->inner)[6])(p->inner, pos);
}

static HRESULT WINAPI bs_SetCurrentPosition(void *self, ULONGLONG pos) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_SetPos_t)VTBL(p->inner)[7])(p->inner, pos);
}

static HRESULT WINAPI bs_IsEndOfStream(void *self, BOOL *eos) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_IsEOS_t)VTBL(p->inner)[8])(p->inner, eos);
}

static HRESULT WINAPI bs_Read(void *self, BYTE *pb, ULONG cb, ULONG *pcbRead) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  ULONGLONG pos = 0;
  ULONGLONG len = 0;
  if (((BS_GetPos_t)VTBL(p->inner)[6])(p->inner, &pos) >= 0 &&
      ((BS_GetLength_t)VTBL(p->inner)[4])(p->inner, &len) >= 0) {
    if (pos >= len) {
      if (pcbRead) {
        *pcbRead = 0;
      }
      return WP_S_OK;
    }
    ULONGLONG avail = len - pos;
    if ((ULONGLONG)cb > avail) {
      cb = (ULONG)avail;
    }
  }
  return ((BS_Read_t)VTBL(p->inner)[9])(p->inner, pb, cb, pcbRead);
}

static HRESULT WINAPI bs_BeginRead(void *self, BYTE *pb, ULONG cb, void *cbk,
                                   void *state) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  ULONGLONG pos = 0;
  ULONGLONG len = 0;
  if (((BS_GetPos_t)VTBL(p->inner)[6])(p->inner, &pos) >= 0 &&
      ((BS_GetLength_t)VTBL(p->inner)[4])(p->inner, &len) >= 0) {
    if (pos >= len) {
      cb = 0;
    } else if ((ULONGLONG)cb > len - pos) {
      cb = (ULONG)(len - pos);
    }
  }
  return ((BS_BeginRead_t)VTBL(p->inner)[10])(p->inner, pb, cb, cbk, state);
}

static HRESULT WINAPI bs_EndRead(void *self, void *res, ULONG *pcbRead) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_EndRead_t)VTBL(p->inner)[11])(p->inner, res, pcbRead);
}

static HRESULT WINAPI bs_Write(void *self, const BYTE *pb, ULONG cb,
                               ULONG *pcbWritten) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_Write_t)VTBL(p->inner)[12])(p->inner, pb, cb, pcbWritten);
}

static HRESULT WINAPI bs_BeginWrite(void *self, const BYTE *pb, ULONG cb,
                                    void *cbk, void *state) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_BeginWrite_t)VTBL(p->inner)[13])(p->inner, pb, cb, cbk, state);
}

static HRESULT WINAPI bs_EndWrite(void *self, void *res, ULONG *pcbWritten) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_EndWrite_t)VTBL(p->inner)[14])(p->inner, res, pcbWritten);
}

static HRESULT WINAPI bs_Seek(void *self, int origin, LONGLONG offset,
                              DWORD flags, ULONGLONG *pos) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_Seek_t)VTBL(p->inner)[15])(p->inner, origin, offset, flags, pos);
}

static HRESULT WINAPI bs_Flush(void *self) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_Flush_t)VTBL(p->inner)[16])(p->inner);
}

static HRESULT WINAPI bs_Close(void *self) {
  wp_bytestream_proxy_t *p = (wp_bytestream_proxy_t *)self;
  return ((BS_Close_t)VTBL(p->inner)[17])(p->inner);
}

static void *g_bytestream_vtbl[18] = {
    (void *)bs_QueryInterface,
    (void *)bs_AddRef,
    (void *)bs_Release,
    (void *)bs_GetCapabilities,
    (void *)bs_GetLength,
    (void *)bs_SetLength,
    (void *)bs_GetCurrentPosition,
    (void *)bs_SetCurrentPosition,
    (void *)bs_IsEndOfStream,
    (void *)bs_Read,
    (void *)bs_BeginRead,
    (void *)bs_EndRead,
    (void *)bs_Write,
    (void *)bs_BeginWrite,
    (void *)bs_EndWrite,
    (void *)bs_Seek,
    (void *)bs_Flush,
    (void *)bs_Close,
};

static void *wrap_bytestream(void *inner) {
  if (!inner) {
    return NULL;
  }
  if (VTBL(inner) == g_bytestream_vtbl) {
    ((AddRef_t)VTBL(inner)[1])(inner);
    return inner;
  }
  wp_bytestream_proxy_t *p = calloc(1, sizeof(*p));
  if (!p) {
    return NULL;
  }
  p->vtbl = g_bytestream_vtbl;
  p->refcount = 1;
  p->inner = inner;
  ((AddRef_t)VTBL(inner)[1])(inner);
  return p;
}

/* --- IMFMediaStream & IMFMediaSourceEx proxies --- */

typedef HRESULT(WINAPI *MFCreateMediaEvent_t)(DWORD met, const GUID *ext,
                                              HRESULT status,
                                              const wp_propvariant_t *val,
                                              void **ppEvent);
typedef HRESULT(WINAPI *EV_CopyAllItems_t)(void *, void *);
typedef HRESULT(WINAPI *EV_GetType_t)(void *, DWORD *);
typedef HRESULT(WINAPI *EV_GetExtendedType_t)(void *, GUID *);
typedef HRESULT(WINAPI *EV_GetStatus_t)(void *, HRESULT *);
typedef HRESULT(WINAPI *EV_GetValue_t)(void *, wp_propvariant_t *);

static MFCreateMediaEvent_t real_MFCreateMediaEvent;

typedef HRESULT(WINAPI *MS_GetEvent_t)(void *, DWORD, void **);
typedef HRESULT(WINAPI *MS_BeginGetEvent_t)(void *, void *, void *);
typedef HRESULT(WINAPI *MS_EndGetEvent_t)(void *, void *, void **);
typedef HRESULT(WINAPI *MS_QueueEvent_t)(void *, DWORD, const GUID *, HRESULT,
                                         const void *);
typedef HRESULT(WINAPI *MS_GetChars_t)(void *, DWORD *);
typedef HRESULT(WINAPI *MS_CreatePD_t)(void *, void **);
typedef HRESULT(WINAPI *MS_Start_t)(void *, void *, const GUID *, const void *);
typedef HRESULT(WINAPI *MS_Stop_t)(void *);
typedef HRESULT(WINAPI *MS_Pause_t)(void *);
typedef HRESULT(WINAPI *MS_Shutdown_t)(void *);

typedef HRESULT(WINAPI *MS_GetSourceAttrs_t)(void *, void **);
typedef HRESULT(WINAPI *MS_GetStreamAttrs_t)(void *, DWORD, void **);
typedef HRESULT(WINAPI *MS_SetD3DManager_t)(void *, void *);

typedef HRESULT(WINAPI *MST_GetStreamDesc_t)(void *, void **);
typedef HRESULT(WINAPI *MST_RequestSample_t)(void *, void *);

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner;        /* IMFMediaSource * */
  void *inner_ex;     /* optional IMFMediaSourceEx * if inner supports it */
  void *outer_source; /* weak IMFMediaSource * seen in BeginGetEvent state */
} wp_mediasource_proxy_t;

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner;        /* IMFMediaStream * */
  void *media_source; /* IMFMediaSource * returned by GetMediaSource (ref'd) */
} wp_mediastream_proxy_t;

static ULONG WINAPI mst_AddRef(void *self) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI mst_Release(void *self) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
    if (p->inner) {
      ((Release_t)VTBL(p->inner)[2])(p->inner);
    }
    if (p->media_source) {
      ((Release_t)VTBL(p->media_source)[2])(p->media_source);
    }
    free(p);
  }
  return (ULONG)rc;
}

static HRESULT WINAPI mst_QueryInterface(void *self, const GUID *riid,
                                         void **ppv) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  if (!ppv) {
    return WP_E_POINTER;
  }
  if (guid_eq(riid, &WP_IID_IUnknown) ||
      guid_eq(riid, &WP_IID_IMFMediaEventGenerator) ||
      guid_eq(riid, &WP_IID_IMFMediaStream)) {
    *ppv = self;
    mst_AddRef(self);
    return WP_S_OK;
  }
  return ((QI_t)VTBL(p->inner)[0])(p->inner, riid, ppv);
}

static HRESULT WINAPI mst_GetEvent(void *self, DWORD flags, void **ev) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  return ((MS_GetEvent_t)VTBL(p->inner)[3])(p->inner, flags, ev);
}

static HRESULT WINAPI mst_BeginGetEvent(void *self, void *cb, void *state) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  return ((MS_BeginGetEvent_t)VTBL(p->inner)[4])(p->inner, cb, state);
}

static HRESULT WINAPI mst_EndGetEvent(void *self, void *res, void **ev) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  return ((MS_EndGetEvent_t)VTBL(p->inner)[5])(p->inner, res, ev);
}

static HRESULT WINAPI mst_QueueEvent(void *self, DWORD met, const GUID *ext,
                                     HRESULT status, const void *val) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  return ((MS_QueueEvent_t)VTBL(p->inner)[6])(p->inner, met, ext, status, val);
}

static HRESULT WINAPI mst_GetMediaSource(void *self, void **ppSource) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  if (!ppSource) {
    return WP_E_POINTER;
  }
  *ppSource = p->media_source;
  ((AddRef_t)VTBL(p->media_source)[1])(p->media_source);
  return WP_S_OK;
}

static HRESULT WINAPI mst_GetStreamDescriptor(void *self, void **ppDesc) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  return ((MST_GetStreamDesc_t)VTBL(p->inner)[8])(p->inner, ppDesc);
}

static HRESULT WINAPI mst_RequestSample(void *self, void *token) {
  wp_mediastream_proxy_t *p = (wp_mediastream_proxy_t *)self;
  return ((MST_RequestSample_t)VTBL(p->inner)[9])(p->inner, token);
}

static void *g_mediastream_vtbl[10] = {
    (void *)mst_QueryInterface,
    (void *)mst_AddRef,
    (void *)mst_Release,
    (void *)mst_GetEvent,
    (void *)mst_BeginGetEvent,
    (void *)mst_EndGetEvent,
    (void *)mst_QueueEvent,
    (void *)mst_GetMediaSource,
    (void *)mst_GetStreamDescriptor,
    (void *)mst_RequestSample,
};

static void maybe_wrap_source_event(wp_mediasource_proxy_t *src,
                                    void **ppEvent) {
  if (!ppEvent || !*ppEvent) {
    return;
  }
  void *ev = *ppEvent;
  DWORD met = 0;
  if (((EV_GetType_t)VTBL(ev)[33])(ev, &met) < 0) {
    return;
  }
  if (met != WP_ME_NEW_STREAM && met != WP_ME_UPDATED_STREAM) {
    return;
  }
  if (!real_MFCreateMediaEvent) {
    HMODULE mfp = LoadLibraryW(L"mfplat.dll");
    real_MFCreateMediaEvent =
        mfp ? (MFCreateMediaEvent_t)(void *)GetProcAddress(mfp,
                                                           "MFCreateMediaEvent")
            : NULL;
    if (!real_MFCreateMediaEvent) {
      return;
    }
  }

  wp_propvariant_t val;
  memset(&val, 0, sizeof(val));
  if (((EV_GetValue_t)VTBL(ev)[36])(ev, &val) < 0) {
    return;
  }
  if (val.vt != WP_VT_UNKNOWN || !val.punkVal) {
    return;
  }
  if (VTBL(val.punkVal) == g_mediastream_vtbl) {
    ((Release_t)VTBL(val.punkVal)[2])(val.punkVal);
    return;
  }

  void *stream = NULL;
  HRESULT hr = ((QI_t)VTBL(val.punkVal)[0])(val.punkVal, &WP_IID_IMFMediaStream,
                                            &stream);
  ((Release_t)VTBL(val.punkVal)[2])(val.punkVal);
  if (hr < 0 || !stream) {
    return;
  }

  wp_mediastream_proxy_t *sp = calloc(1, sizeof(*sp));
  if (!sp) {
    ((Release_t)VTBL(stream)[2])(stream);
    return;
  }
  sp->vtbl = g_mediastream_vtbl;
  sp->refcount = 1;
  sp->inner = stream; /* transfers ref from QI */
  sp->media_source = src->outer_source ? src->outer_source : (void *)src;
  ((AddRef_t)VTBL(sp->media_source)[1])(sp->media_source);

  GUID ext;
  memset(&ext, 0, sizeof(ext));
  ((EV_GetExtendedType_t)VTBL(ev)[34])(ev, &ext);
  HRESULT status = WP_S_OK;
  ((EV_GetStatus_t)VTBL(ev)[35])(ev, &status);

  wp_propvariant_t new_val;
  memset(&new_val, 0, sizeof(new_val));
  new_val.vt = WP_VT_UNKNOWN;
  new_val.punkVal = sp;

  void *new_ev = NULL;
  hr = real_MFCreateMediaEvent(met, &ext, status, &new_val, &new_ev);
  mst_Release(sp);
  if (hr < 0 || !new_ev) {
    return;
  }
  ((EV_CopyAllItems_t)VTBL(ev)[32])(ev, new_ev);
  ((Release_t)VTBL(ev)[2])(ev);
  *ppEvent = new_ev;
}

static ULONG WINAPI ms_AddRef(void *self) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI ms_Release(void *self) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
    if (p->inner_ex) {
      ((Release_t)VTBL(p->inner_ex)[2])(p->inner_ex);
    }
    if (p->inner) {
      ((Release_t)VTBL(p->inner)[2])(p->inner);
    }
    free(p);
  }
  return (ULONG)rc;
}

static HRESULT WINAPI ms_QueryInterface(void *self, const GUID *riid,
                                        void **ppv) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  if (!ppv) {
    return WP_E_POINTER;
  }
  if (guid_eq(riid, &WP_IID_IUnknown) ||
      guid_eq(riid, &WP_IID_IMFMediaEventGenerator) ||
      guid_eq(riid, &WP_IID_IMFMediaSource) ||
      guid_eq(riid, &WP_IID_IMFMediaSourceEx)) {
    *ppv = self;
    ms_AddRef(self);
    return WP_S_OK;
  }
  return ((QI_t)VTBL(p->inner)[0])(p->inner, riid, ppv);
}

static HRESULT WINAPI ms_GetEvent(void *self, DWORD flags, void **ev) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  HRESULT hr = ((MS_GetEvent_t)VTBL(p->inner)[3])(p->inner, flags, ev);
  if (hr >= 0) {
    maybe_wrap_source_event(p, ev);
  }
  return hr;
}

static HRESULT WINAPI ms_BeginGetEvent(void *self, void *cb, void *state) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  if (state && state != self) {
    void *outer = NULL;
    if (((QI_t)VTBL(state)[0])(state, &WP_IID_IMFMediaSource, &outer) >= 0 &&
        outer) {
      p->outer_source = outer;
      ((Release_t)VTBL(outer)[2])(outer);
    }
  }
  return ((MS_BeginGetEvent_t)VTBL(p->inner)[4])(p->inner, cb, state);
}

static HRESULT WINAPI ms_EndGetEvent(void *self, void *res, void **ev) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  HRESULT hr = ((MS_EndGetEvent_t)VTBL(p->inner)[5])(p->inner, res, ev);
  if (hr >= 0) {
    maybe_wrap_source_event(p, ev);
  }
  return hr;
}

static HRESULT WINAPI ms_QueueEvent(void *self, DWORD met, const GUID *ext,
                                    HRESULT status, const void *val) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_QueueEvent_t)VTBL(p->inner)[6])(p->inner, met, ext, status, val);
}

static HRESULT WINAPI ms_GetCharacteristics(void *self, DWORD *chars) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_GetChars_t)VTBL(p->inner)[7])(p->inner, chars);
}

static HRESULT WINAPI ms_CreatePresentationDescriptor(void *self, void **pd) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_CreatePD_t)VTBL(p->inner)[8])(p->inner, pd);
}

static HRESULT WINAPI ms_Start(void *self, void *pd, const GUID *fmt,
                               const void *pos) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_Start_t)VTBL(p->inner)[9])(p->inner, pd, fmt, pos);
}

static HRESULT WINAPI ms_Stop(void *self) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_Stop_t)VTBL(p->inner)[10])(p->inner);
}

static HRESULT WINAPI ms_Pause(void *self) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_Pause_t)VTBL(p->inner)[11])(p->inner);
}

static HRESULT WINAPI ms_Shutdown(void *self) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_Shutdown_t)VTBL(p->inner)[12])(p->inner);
}

static HRESULT WINAPI ms_GetSourceAttributes(void *self, void **attrs) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  if (p->inner_ex) {
    return ((MS_GetSourceAttrs_t)VTBL(p->inner_ex)[13])(p->inner_ex, attrs);
  }
  if (attrs) {
    *attrs = NULL;
  }
  return WP_E_NOTIMPL;
}

static HRESULT WINAPI ms_GetStreamAttributes(void *self, DWORD stream_id,
                                             void **attrs) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  if (p->inner_ex) {
    return ((MS_GetStreamAttrs_t)VTBL(p->inner_ex)[14])(p->inner_ex, stream_id,
                                                        attrs);
  }
  if (attrs) {
    *attrs = NULL;
  }
  return WP_E_NOTIMPL;
}

static HRESULT WINAPI ms_SetD3DManager(void *self, void *mgr) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  if (p->inner_ex) {
    return ((MS_SetD3DManager_t)VTBL(p->inner_ex)[15])(p->inner_ex, mgr);
  }
  return WP_E_NOTIMPL;
}

static void *g_mediasource_vtbl[16] = {
    (void *)ms_QueryInterface,
    (void *)ms_AddRef,
    (void *)ms_Release,
    (void *)ms_GetEvent,
    (void *)ms_BeginGetEvent,
    (void *)ms_EndGetEvent,
    (void *)ms_QueueEvent,
    (void *)ms_GetCharacteristics,
    (void *)ms_CreatePresentationDescriptor,
    (void *)ms_Start,
    (void *)ms_Stop,
    (void *)ms_Pause,
    (void *)ms_Shutdown,
    (void *)ms_GetSourceAttributes,
    (void *)ms_GetStreamAttributes,
    (void *)ms_SetD3DManager,
};

static void maybe_wrap_mediasource(int obj_type, void **ppObject) {
  if (obj_type != WP_MF_OBJECT_MEDIASOURCE || !ppObject || !*ppObject) {
    return;
  }
  void *obj = *ppObject;
  if (VTBL(obj) == g_mediasource_vtbl) {
    return;
  }
  void *ms = NULL;
  if (((QI_t)VTBL(obj)[0])(obj, &WP_IID_IMFMediaSource, &ms) < 0 || !ms) {
    return;
  }
  void *ex = NULL;
  if (((QI_t)VTBL(obj)[0])(obj, &WP_IID_IMFMediaSourceEx, &ex) < 0) {
    ex = NULL;
  }
  wp_mediasource_proxy_t *p = calloc(1, sizeof(*p));
  if (!p) {
    if (ex) {
      ((Release_t)VTBL(ex)[2])(ex);
    }
    ((Release_t)VTBL(ms)[2])(ms);
    return;
  }
  p->vtbl = g_mediasource_vtbl;
  p->refcount = 1;
  p->inner = ms;    /* transfers ref from QI */
  p->inner_ex = ex; /* transfers ref from QI if non-NULL */
  ((Release_t)VTBL(obj)[2])(obj);
  *ppObject = p;
}

/* --- IMFSourceResolver proxy --- */

typedef HRESULT(WINAPI *SR_CreateFromURL_t)(void *, LPCWSTR, DWORD, void *,
                                            int *, void **);
typedef HRESULT(WINAPI *SR_CreateFromBS_t)(void *, void *, LPCWSTR, DWORD,
                                           void *, int *, void **);
typedef HRESULT(WINAPI *SR_BeginFromURL_t)(void *, LPCWSTR, DWORD, void *,
                                           void **, void *, void *);
typedef HRESULT(WINAPI *SR_EndFromURL_t)(void *, void *, int *, void **);
typedef HRESULT(WINAPI *SR_BeginFromBS_t)(void *, void *, LPCWSTR, DWORD,
                                          void *, void **, void *, void *);
typedef HRESULT(WINAPI *SR_EndFromBS_t)(void *, void *, int *, void **);
typedef HRESULT(WINAPI *SR_Cancel_t)(void *, void *);

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner;
} wp_resolver_proxy_t;

static ULONG WINAPI sr_AddRef(void *self) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI sr_Release(void *self) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
    if (p->inner) {
      ((Release_t)VTBL(p->inner)[2])(p->inner);
    }
    free(p);
  }
  return (ULONG)rc;
}

static HRESULT WINAPI sr_QueryInterface(void *self, const GUID *riid,
                                        void **ppv) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  if (!ppv) {
    return WP_E_POINTER;
  }
  if (guid_eq(riid, &WP_IID_IUnknown) ||
      guid_eq(riid, &WP_IID_IMFSourceResolver)) {
    *ppv = self;
    sr_AddRef(self);
    return WP_S_OK;
  }
  return ((QI_t)VTBL(p->inner)[0])(p->inner, riid, ppv);
}

static HRESULT WINAPI sr_CreateObjectFromURL(void *self, LPCWSTR url,
                                             DWORD flags, void *props,
                                             int *obj_type, void **ppObject) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  HRESULT hr = ((SR_CreateFromURL_t)VTBL(p->inner)[3])(
      p->inner, url, flags, props, obj_type, ppObject);
  if (hr >= 0 && obj_type) {
    maybe_wrap_mediasource(*obj_type, ppObject);
  }
  return hr;
}

static HRESULT WINAPI sr_CreateObjectFromByteStream(void *self, void *stream,
                                                    LPCWSTR url, DWORD flags,
                                                    void *props, int *obj_type,
                                                    void **ppObject) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  void *wrapped = wrap_bytestream(stream);
  HRESULT hr = ((SR_CreateFromBS_t)VTBL(p->inner)[4])(
      p->inner, wrapped ? wrapped : stream, url, flags, props, obj_type,
      ppObject);
  if (wrapped) {
    bs_Release(wrapped);
  }
  if (hr >= 0 && obj_type) {
    maybe_wrap_mediasource(*obj_type, ppObject);
  }
  return hr;
}

static HRESULT WINAPI sr_BeginCreateObjectFromURL(void *self, LPCWSTR url,
                                                  DWORD flags, void *props,
                                                  void **cookie, void *cbk,
                                                  void *state) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  return ((SR_BeginFromURL_t)VTBL(p->inner)[5])(p->inner, url, flags, props,
                                                cookie, cbk, state);
}

static HRESULT WINAPI sr_EndCreateObjectFromURL(void *self, void *result,
                                                int *obj_type,
                                                void **ppObject) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  HRESULT hr = ((SR_EndFromURL_t)VTBL(p->inner)[6])(p->inner, result, obj_type,
                                                    ppObject);
  if (hr >= 0 && obj_type) {
    maybe_wrap_mediasource(*obj_type, ppObject);
  }
  return hr;
}

static HRESULT WINAPI sr_BeginCreateObjectFromByteStream(
    void *self, void *stream, LPCWSTR url, DWORD flags, void *props,
    void **cookie, void *cbk, void *state) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  void *wrapped = wrap_bytestream(stream);
  HRESULT hr = ((SR_BeginFromBS_t)VTBL(p->inner)[7])(
      p->inner, wrapped ? wrapped : stream, url, flags, props, cookie, cbk,
      state);
  if (wrapped) {
    bs_Release(wrapped);
  }
  return hr;
}

static HRESULT WINAPI sr_EndCreateObjectFromByteStream(void *self, void *result,
                                                       int *obj_type,
                                                       void **ppObject) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  HRESULT hr =
      ((SR_EndFromBS_t)VTBL(p->inner)[8])(p->inner, result, obj_type, ppObject);
  if (hr >= 0 && obj_type) {
    maybe_wrap_mediasource(*obj_type, ppObject);
  }
  return hr;
}

static HRESULT WINAPI sr_CancelObjectCreation(void *self, void *cookie) {
  wp_resolver_proxy_t *p = (wp_resolver_proxy_t *)self;
  return ((SR_Cancel_t)VTBL(p->inner)[9])(p->inner, cookie);
}

static void *g_resolver_vtbl[10] = {
    (void *)sr_QueryInterface,
    (void *)sr_AddRef,
    (void *)sr_Release,
    (void *)sr_CreateObjectFromURL,
    (void *)sr_CreateObjectFromByteStream,
    (void *)sr_BeginCreateObjectFromURL,
    (void *)sr_EndCreateObjectFromURL,
    (void *)sr_BeginCreateObjectFromByteStream,
    (void *)sr_EndCreateObjectFromByteStream,
    (void *)sr_CancelObjectCreation,
};

/* --- IMFMediaEngineNotify / IMFMediaEngineEx / ClassFactory proxies --- */

typedef HRESULT(WINAPI *ATTR_GetUnknown_t)(void *, const GUID *, const GUID *,
                                           void **);
typedef HRESULT(WINAPI *ATTR_SetUnknown_t)(void *, const GUID *, void *);
typedef HRESULT(WINAPI *MEN_EventNotify_t)(void *, DWORD, ULONG_PTR, DWORD);
typedef HRESULT(WINAPI *MECF_CreateInstance_t)(void *, DWORD, void *, void **);
typedef HRESULT(WINAPI *MECF_CreateTimeRange_t)(void *, void **);
typedef HRESULT(WINAPI *MECF_CreateError_t)(void *, void **);

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner; /* IMFMediaEngineNotify * */
  volatile LONG awaiting_frame;
} wp_menotify_proxy_t;

static ULONG WINAPI men_AddRef(void *self) {
  wp_menotify_proxy_t *p = (wp_menotify_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI men_Release(void *self) {
  wp_menotify_proxy_t *p = (wp_menotify_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
    if (p->inner) {
      ((Release_t)VTBL(p->inner)[2])(p->inner);
    }
    free(p);
  }
  return (ULONG)rc;
}

static HRESULT WINAPI men_QueryInterface(void *self, const GUID *riid,
                                         void **ppv) {
  wp_menotify_proxy_t *p = (wp_menotify_proxy_t *)self;
  if (!ppv) {
    return WP_E_POINTER;
  }
  if (guid_eq(riid, &WP_IID_IUnknown) ||
      guid_eq(riid, &WP_IID_IMFMediaEngineNotify)) {
    *ppv = self;
    men_AddRef(self);
    return WP_S_OK;
  }
  return ((QI_t)VTBL(p->inner)[0])(p->inner, riid, ppv);
}

static HRESULT WINAPI men_EventNotify(void *self, DWORD event, ULONG_PTR param1,
                                      DWORD param2) {
  wp_menotify_proxy_t *p = (wp_menotify_proxy_t *)self;
  if (event == WP_MF_MEDIA_ENGINE_EVENT_SEEKING ||
      event == WP_MF_MEDIA_ENGINE_EVENT_ENDED) {
    InterlockedCompareExchange(&p->awaiting_frame, 1, 0);
  }
  return ((MEN_EventNotify_t)VTBL(p->inner)[3])(p->inner, event, param1,
                                                param2);
}

static void *g_menotify_vtbl[4] = {
    (void *)men_QueryInterface,
    (void *)men_AddRef,
    (void *)men_Release,
    (void *)men_EventNotify,
};

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner;                 /* IMFMediaEngine * */
  void *inner_ex;              /* IMFMediaEngineEx * (optional) */
  wp_menotify_proxy_t *notify; /* optional, ref'd */
} wp_mediaengine_proxy_t;

static ULONG WINAPI me_AddRef(void *self) {
  wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI me_Release(void *self) {
  wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
    if (p->notify) {
      men_Release(p->notify);
    }
    if (p->inner_ex) {
      ((Release_t)VTBL(p->inner_ex)[2])(p->inner_ex);
    }
    if (p->inner) {
      ((Release_t)VTBL(p->inner)[2])(p->inner);
    }
    free(p);
  }
  return (ULONG)rc;
}

static HRESULT WINAPI me_QueryInterface(void *self, const GUID *riid,
                                        void **ppv) {
  wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;
  if (!ppv) {
    return WP_E_POINTER;
  }
  if (guid_eq(riid, &WP_IID_IUnknown) ||
      guid_eq(riid, &WP_IID_IMFMediaEngine) ||
      (p->inner_ex && guid_eq(riid, &WP_IID_IMFMediaEngineEx))) {
    *ppv = self;
    me_AddRef(self);
    return WP_S_OK;
  }
  return ((QI_t)VTBL(p->inner)[0])(p->inner, riid, ppv);
}

#define ME_FWD0(slot, ret, fld)                                                \
  static ret WINAPI me_s##slot(void *self) {                                   \
    wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;                \
    typedef ret(WINAPI * fn_t)(void *);                                        \
    return ((fn_t)VTBL(p->fld)[slot])(p->fld);                                 \
  }
#define ME_FWD1(slot, ret, t1, fld)                                            \
  static ret WINAPI me_s##slot(void *self, t1 a1) {                            \
    wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;                \
    typedef ret(WINAPI * fn_t)(void *, t1);                                    \
    return ((fn_t)VTBL(p->fld)[slot])(p->fld, a1);                             \
  }
#define ME_FWD2(slot, ret, t1, t2, fld)                                        \
  static ret WINAPI me_s##slot(void *self, t1 a1, t2 a2) {                     \
    wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;                \
    typedef ret(WINAPI * fn_t)(void *, t1, t2);                                \
    return ((fn_t)VTBL(p->fld)[slot])(p->fld, a1, a2);                         \
  }
#define ME_FWD3(slot, ret, t1, t2, t3, fld)                                    \
  static ret WINAPI me_s##slot(void *self, t1 a1, t2 a2, t3 a3) {              \
    wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;                \
    typedef ret(WINAPI * fn_t)(void *, t1, t2, t3);                            \
    return ((fn_t)VTBL(p->fld)[slot])(p->fld, a1, a2, a3);                     \
  }

ME_FWD1(3, HRESULT, void *, inner)
ME_FWD1(4, HRESULT, DWORD, inner)
ME_FWD1(5, HRESULT, void *, inner)
ME_FWD1(6, HRESULT, void *, inner)
ME_FWD1(7, HRESULT, void *, inner)
ME_FWD0(8, USHORT, inner)
ME_FWD0(9, DWORD, inner)
ME_FWD1(10, HRESULT, DWORD, inner)
ME_FWD1(11, HRESULT, void *, inner)
ME_FWD0(12, HRESULT, inner)
ME_FWD2(13, HRESULT, void *, void *, inner)
ME_FWD0(14, USHORT, inner)
ME_FWD0(15, BOOL, inner)
ME_FWD0(16, double, inner)
ME_FWD1(17, HRESULT, double, inner)
ME_FWD0(18, double, inner)
ME_FWD0(19, double, inner)
ME_FWD0(20, BOOL, inner)
ME_FWD0(21, double, inner)
ME_FWD1(22, HRESULT, double, inner)
ME_FWD0(23, double, inner)
ME_FWD1(24, HRESULT, double, inner)
ME_FWD1(25, HRESULT, void *, inner)
ME_FWD1(26, HRESULT, void *, inner)
ME_FWD0(27, BOOL, inner)
ME_FWD0(28, BOOL, inner)
ME_FWD1(29, HRESULT, BOOL, inner)
ME_FWD0(30, BOOL, inner)
ME_FWD1(31, HRESULT, BOOL, inner)
ME_FWD0(32, HRESULT, inner)
ME_FWD0(33, HRESULT, inner)
ME_FWD0(34, BOOL, inner)
ME_FWD1(35, HRESULT, BOOL, inner)
ME_FWD0(36, double, inner)
ME_FWD1(37, HRESULT, double, inner)
ME_FWD0(38, BOOL, inner)
ME_FWD0(39, BOOL, inner)
ME_FWD2(40, HRESULT, void *, void *, inner)
ME_FWD2(41, HRESULT, void *, void *, inner)
ME_FWD0(42, HRESULT, inner)

static HRESULT WINAPI me_TransferVideoFrame(void *self, void *surface,
                                            const void *src, const void *dst,
                                            const void *border) {
  wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;
  if (p->notify && p->notify->awaiting_frame) {
    return WP_S_OK;
  }
  typedef HRESULT(WINAPI * fn_t)(void *, void *, const void *, const void *,
                                 const void *);
  return ((fn_t)VTBL(p->inner)[43])(p->inner, surface, src, dst, border);
}

static HRESULT WINAPI me_OnVideoStreamTick(void *self, LONGLONG *pts) {
  wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;
  typedef HRESULT(WINAPI * fn_t)(void *, LONGLONG *);
  HRESULT hr = ((fn_t)VTBL(p->inner)[44])(p->inner, pts);
  if (hr == WP_S_OK && p->notify) {
    InterlockedCompareExchange(&p->notify->awaiting_frame, 0, 1);
  }
  return hr;
}

static HRESULT WINAPI me_SetSourceFromByteStream(void *self, void *stream,
                                                 void *url) {
  wp_mediaengine_proxy_t *p = (wp_mediaengine_proxy_t *)self;
  typedef HRESULT(WINAPI * fn_t)(void *, void *, void *);
  void *wrapped = wrap_bytestream(stream);
  HRESULT hr = ((fn_t)VTBL(p->inner_ex)[45])(p->inner_ex,
                                             wrapped ? wrapped : stream, url);
  if (wrapped) {
    bs_Release(wrapped);
  }
  return hr;
}

ME_FWD2(46, HRESULT, DWORD, void *, inner_ex)
ME_FWD3(47, HRESULT, const void *, const void *, const void *, inner_ex)
ME_FWD0(48, double, inner_ex)
ME_FWD1(49, HRESULT, double, inner_ex)
ME_FWD1(50, BOOL, double, inner_ex)
ME_FWD1(51, HRESULT, BOOL, inner_ex)
ME_FWD1(52, HRESULT, void *, inner_ex)
ME_FWD2(53, HRESULT, const void *, void *, inner_ex)
ME_FWD1(54, HRESULT, void *, inner_ex)
ME_FWD3(55, HRESULT, DWORD, const void *, void *, inner_ex)
ME_FWD2(56, HRESULT, DWORD, void *, inner_ex)
ME_FWD2(57, HRESULT, DWORD, BOOL, inner_ex)
ME_FWD0(58, HRESULT, inner_ex)
ME_FWD1(59, HRESULT, void *, inner_ex)
ME_FWD2(60, HRESULT, void *, BOOL, inner_ex)
ME_FWD2(61, HRESULT, void *, BOOL, inner_ex)
ME_FWD0(62, HRESULT, inner_ex)
ME_FWD1(63, HRESULT, double, inner_ex)
ME_FWD1(64, HRESULT, void *, inner_ex)
ME_FWD0(65, HRESULT, inner_ex)
ME_FWD0(66, BOOL, inner_ex)
ME_FWD1(67, HRESULT, void *, inner_ex)
ME_FWD1(68, HRESULT, DWORD, inner_ex)
ME_FWD1(69, HRESULT, void *, inner_ex)
ME_FWD1(70, HRESULT, DWORD, inner_ex)
ME_FWD1(71, HRESULT, BOOL, inner_ex)
ME_FWD1(72, HRESULT, void *, inner_ex)
ME_FWD1(73, HRESULT, BOOL, inner_ex)
ME_FWD1(74, HRESULT, void *, inner_ex)
ME_FWD1(75, HRESULT, UINT32, inner_ex)
ME_FWD1(76, HRESULT, void *, inner_ex)
ME_FWD1(77, HRESULT, UINT32, inner_ex)
ME_FWD1(78, HRESULT, void *, inner_ex)
ME_FWD1(79, HRESULT, BOOL, inner_ex)
ME_FWD2(80, HRESULT, double, DWORD, inner_ex)
ME_FWD1(81, HRESULT, BOOL, inner_ex)

static void *g_mediaengine_vtbl[82] = {
    (void *)me_QueryInterface,
    (void *)me_AddRef,
    (void *)me_Release,
    (void *)me_s3,
    (void *)me_s4,
    (void *)me_s5,
    (void *)me_s6,
    (void *)me_s7,
    (void *)me_s8,
    (void *)me_s9,
    (void *)me_s10,
    (void *)me_s11,
    (void *)me_s12,
    (void *)me_s13,
    (void *)me_s14,
    (void *)me_s15,
    (void *)me_s16,
    (void *)me_s17,
    (void *)me_s18,
    (void *)me_s19,
    (void *)me_s20,
    (void *)me_s21,
    (void *)me_s22,
    (void *)me_s23,
    (void *)me_s24,
    (void *)me_s25,
    (void *)me_s26,
    (void *)me_s27,
    (void *)me_s28,
    (void *)me_s29,
    (void *)me_s30,
    (void *)me_s31,
    (void *)me_s32,
    (void *)me_s33,
    (void *)me_s34,
    (void *)me_s35,
    (void *)me_s36,
    (void *)me_s37,
    (void *)me_s38,
    (void *)me_s39,
    (void *)me_s40,
    (void *)me_s41,
    (void *)me_s42,
    (void *)me_TransferVideoFrame,
    (void *)me_OnVideoStreamTick,
    (void *)me_SetSourceFromByteStream,
    (void *)me_s46,
    (void *)me_s47,
    (void *)me_s48,
    (void *)me_s49,
    (void *)me_s50,
    (void *)me_s51,
    (void *)me_s52,
    (void *)me_s53,
    (void *)me_s54,
    (void *)me_s55,
    (void *)me_s56,
    (void *)me_s57,
    (void *)me_s58,
    (void *)me_s59,
    (void *)me_s60,
    (void *)me_s61,
    (void *)me_s62,
    (void *)me_s63,
    (void *)me_s64,
    (void *)me_s65,
    (void *)me_s66,
    (void *)me_s67,
    (void *)me_s68,
    (void *)me_s69,
    (void *)me_s70,
    (void *)me_s71,
    (void *)me_s72,
    (void *)me_s73,
    (void *)me_s74,
    (void *)me_s75,
    (void *)me_s76,
    (void *)me_s77,
    (void *)me_s78,
    (void *)me_s79,
    (void *)me_s80,
    (void *)me_s81,
};

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner; /* IMFMediaEngineClassFactory * */
} wp_mefactory_proxy_t;

static ULONG WINAPI mecf_AddRef(void *self) {
  wp_mefactory_proxy_t *p = (wp_mefactory_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI mecf_Release(void *self) {
  wp_mefactory_proxy_t *p = (wp_mefactory_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
    if (p->inner) {
      ((Release_t)VTBL(p->inner)[2])(p->inner);
    }
    free(p);
  }
  return (ULONG)rc;
}

static HRESULT WINAPI mecf_QueryInterface(void *self, const GUID *riid,
                                          void **ppv) {
  wp_mefactory_proxy_t *p = (wp_mefactory_proxy_t *)self;
  if (!ppv) {
    return WP_E_POINTER;
  }
  if (guid_eq(riid, &WP_IID_IUnknown) ||
      guid_eq(riid, &WP_IID_IMFMediaEngineClassFactory)) {
    *ppv = self;
    mecf_AddRef(self);
    return WP_S_OK;
  }
  return ((QI_t)VTBL(p->inner)[0])(p->inner, riid, ppv);
}

static HRESULT WINAPI mecf_CreateInstance(void *self, DWORD flags, void *attrs,
                                          void **ppEngine) {
  wp_mefactory_proxy_t *p = (wp_mefactory_proxy_t *)self;
  wp_menotify_proxy_t *np = NULL;

  if (attrs) {
    void *cb = NULL;
    if (((ATTR_GetUnknown_t)VTBL(attrs)[17])(
            attrs, &WP_MF_MEDIA_ENGINE_CALLBACK, &WP_IID_IMFMediaEngineNotify,
            &cb) >= 0 &&
        cb) {
      np = calloc(1, sizeof(*np));
      if (np) {
        np->vtbl = g_menotify_vtbl;
        np->refcount = 1;
        np->inner = cb; /* transfers ref from GetUnknown */
        ((ATTR_SetUnknown_t)VTBL(attrs)[27])(attrs,
                                             &WP_MF_MEDIA_ENGINE_CALLBACK, np);
      } else {
        ((Release_t)VTBL(cb)[2])(cb);
      }
    }
  }

  void *inner_me = NULL;
  HRESULT hr = ((MECF_CreateInstance_t)VTBL(p->inner)[3])(p->inner, flags,
                                                          attrs, &inner_me);

  if (np && attrs) {
    ((ATTR_SetUnknown_t)VTBL(attrs)[27])(attrs, &WP_MF_MEDIA_ENGINE_CALLBACK,
                                         np->inner);
  }

  if (hr < 0 || !inner_me || !ppEngine) {
    if (np) {
      men_Release(np);
    }
    if (inner_me) {
      ((Release_t)VTBL(inner_me)[2])(inner_me);
    }
    return hr;
  }

  wp_mediaengine_proxy_t *me = calloc(1, sizeof(*me));
  if (!me) {
    if (np) {
      men_Release(np);
    }
    *ppEngine = inner_me;
    return hr;
  }
  me->vtbl = g_mediaengine_vtbl;
  me->refcount = 1;
  me->inner = inner_me;
  me->notify = np; /* transfers ref */
  if (((QI_t)VTBL(inner_me)[0])(inner_me, &WP_IID_IMFMediaEngineEx,
                                &me->inner_ex) < 0) {
    me->inner_ex = NULL;
  }
  *ppEngine = me;
  return hr;
}

static HRESULT WINAPI mecf_CreateTimeRange(void *self, void **ppRange) {
  wp_mefactory_proxy_t *p = (wp_mefactory_proxy_t *)self;
  return ((MECF_CreateTimeRange_t)VTBL(p->inner)[4])(p->inner, ppRange);
}

static HRESULT WINAPI mecf_CreateError(void *self, void **ppError) {
  wp_mefactory_proxy_t *p = (wp_mefactory_proxy_t *)self;
  return ((MECF_CreateError_t)VTBL(p->inner)[5])(p->inner, ppError);
}

static void *g_mefactory_vtbl[6] = {
    (void *)mecf_QueryInterface,  (void *)mecf_AddRef,
    (void *)mecf_Release,         (void *)mecf_CreateInstance,
    (void *)mecf_CreateTimeRange, (void *)mecf_CreateError,
};

/* --- Export hooks --- */

typedef HRESULT(WINAPI *MFCreateSourceReaderFromByteStream_t)(void *stream,
                                                              void *attrs,
                                                              void **reader);
typedef HRESULT(WINAPI *MFCreateSourceResolver_t)(void **resolver);
typedef HRESULT(WINAPI *CoCreateInstance_t)(const GUID *rclsid, void *outer,
                                            DWORD clsctx, const GUID *riid,
                                            void **ppv);

static MFCreateSourceReaderFromByteStream_t
    real_MFCreateSourceReaderFromByteStream;
static MFCreateSourceResolver_t real_MFCreateSourceResolver;
static CoCreateInstance_t real_CoCreateInstance;

static HRESULT WINAPI fake_CoCreateInstance(const GUID *rclsid, void *outer,
                                            DWORD clsctx, const GUID *riid,
                                            void **ppv) {
  if (!real_CoCreateInstance) {
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    real_CoCreateInstance = ole ? (CoCreateInstance_t)(void *)GetProcAddress(
                                      ole, "CoCreateInstance")
                                : NULL;
    if (!real_CoCreateInstance) {
      return (HRESULT)0x8007007F;
    }
  }
  HRESULT hr = real_CoCreateInstance(rclsid, outer, clsctx, riid, ppv);
  if (hr < 0 || !ppv || !*ppv || !rclsid || !riid) {
    return hr;
  }
  if (!guid_eq(rclsid, &WP_CLSID_MFMediaEngineClassFactory)) {
    return hr;
  }
  if (!guid_eq(riid, &WP_IID_IMFMediaEngineClassFactory) &&
      !guid_eq(riid, &WP_IID_IUnknown)) {
    return hr;
  }
  void *cf = NULL;
  if (((QI_t)VTBL(*ppv)[0])(*ppv, &WP_IID_IMFMediaEngineClassFactory, &cf) <
          0 ||
      !cf) {
    return hr;
  }
  wp_mefactory_proxy_t *p = calloc(1, sizeof(*p));
  if (!p) {
    ((Release_t)VTBL(cf)[2])(cf);
    return hr;
  }
  p->vtbl = g_mefactory_vtbl;
  p->refcount = 1;
  p->inner = cf; /* transfers ref from QI */
  ((Release_t)VTBL(*ppv)[2])(*ppv);
  *ppv = p;
  return hr;
}

static HRESULT WINAPI fake_MFCreateSourceReaderFromByteStream(void *stream,
                                                              void *attrs,
                                                              void **reader) {
  if (!real_MFCreateSourceReaderFromByteStream) {
    HMODULE mfrw = LoadLibraryW(L"mfreadwrite.dll");
    real_MFCreateSourceReaderFromByteStream =
        mfrw ? (MFCreateSourceReaderFromByteStream_t)(void *)GetProcAddress(
                   mfrw, "MFCreateSourceReaderFromByteStream")
             : NULL;
    if (!real_MFCreateSourceReaderFromByteStream) {
      return (HRESULT)0x8007007F;
    }
  }
  void *wrapped = wrap_bytestream(stream);
  HRESULT hr = real_MFCreateSourceReaderFromByteStream(
      wrapped ? wrapped : stream, attrs, reader);
  if (wrapped) {
    bs_Release(wrapped);
  }
  return hr;
}

static HRESULT WINAPI fake_MFCreateSourceResolver(void **resolver) {
  if (!real_MFCreateSourceResolver) {
    HMODULE mf = LoadLibraryW(L"mf.dll");
    real_MFCreateSourceResolver =
        mf ? (MFCreateSourceResolver_t)(void *)GetProcAddress(
                 mf, "MFCreateSourceResolver")
           : NULL;
    if (!real_MFCreateSourceResolver) {
      HMODULE mfp = LoadLibraryW(L"mfplat.dll");
      real_MFCreateSourceResolver =
          mfp ? (MFCreateSourceResolver_t)(void *)GetProcAddress(
                    mfp, "MFCreateSourceResolver")
              : NULL;
    }
    if (!real_MFCreateSourceResolver) {
      return (HRESULT)0x8007007F;
    }
  }
  HRESULT hr = real_MFCreateSourceResolver(resolver);
  if (hr < 0 || !resolver || !*resolver) {
    return hr;
  }
  wp_resolver_proxy_t *p = calloc(1, sizeof(*p));
  if (!p) {
    return hr;
  }
  p->vtbl = g_resolver_vtbl;
  p->refcount = 1;
  p->inner = *resolver;
  *resolver = p;
  return hr;
}

void install_mf_compat_hooks(void) {
  HMODULE exe = GetModuleHandleW(NULL);

  BOOL sr_hooked =
      patch_delay_iat(
          exe, "MFReadWrite.dll", "MFCreateSourceReaderFromByteStream",
          (FARPROC)(void *)fake_MFCreateSourceReaderFromByteStream) != NULL;
  FARPROC iat_sr =
      patch_iat(exe, "MFReadWrite.dll", "MFCreateSourceReaderFromByteStream",
                (FARPROC)(void *)fake_MFCreateSourceReaderFromByteStream);
  if (iat_sr) {
    real_MFCreateSourceReaderFromByteStream =
        (MFCreateSourceReaderFromByteStream_t)(void *)iat_sr;
    sr_hooked = TRUE;
  }

  BOOL res_hooked =
      patch_delay_iat(exe, "MF.dll", "MFCreateSourceResolver",
                      (FARPROC)(void *)fake_MFCreateSourceResolver) != NULL;
  FARPROC iat_res = patch_iat(exe, "MF.dll", "MFCreateSourceResolver",
                              (FARPROC)(void *)fake_MFCreateSourceResolver);
  if (iat_res) {
    real_MFCreateSourceResolver = (MFCreateSourceResolver_t)(void *)iat_res;
    res_hooked = TRUE;
  }
  if (!res_hooked) {
    res_hooked =
        patch_delay_iat(exe, "MFPlat.DLL", "MFCreateSourceResolver",
                        (FARPROC)(void *)fake_MFCreateSourceResolver) != NULL;
    iat_res = patch_iat(exe, "MFPlat.DLL", "MFCreateSourceResolver",
                        (FARPROC)(void *)fake_MFCreateSourceResolver);
    if (iat_res) {
      real_MFCreateSourceResolver = (MFCreateSourceResolver_t)(void *)iat_res;
      res_hooked = TRUE;
    }
  }

  BOOL co_hooked =
      patch_delay_iat(exe, "ole32.dll", "CoCreateInstance",
                      (FARPROC)(void *)fake_CoCreateInstance) != NULL;
  FARPROC iat_co = patch_iat(exe, "ole32.dll", "CoCreateInstance",
                             (FARPROC)(void *)fake_CoCreateInstance);
  if (iat_co) {
    real_CoCreateInstance = (CoCreateInstance_t)(void *)iat_co;
    co_hooked = TRUE;
  }

  char buf[128];
  wsprintfA(buf, "mf_compat: SourceReader=%d SourceResolver=%d CoCreate=%d",
            sr_hooked ? 1 : 0, res_hooked ? 1 : 0, co_hooked ? 1 : 0);
  debug_log(buf);
}
