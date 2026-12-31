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
 *    called. Wrapping the returned IMFMediaSource in a minimal IMFMediaSourceEx
 *    proxy keeps all IMFMediaSource calls working cleanly.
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

/* --- IMFMediaSourceEx proxy --- */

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

typedef struct {
  void **vtbl;
  volatile LONG refcount;
  void *inner; /* IMFMediaSource * */
} wp_mediasource_proxy_t;

static ULONG WINAPI ms_AddRef(void *self) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return (ULONG)ref_add(&p->refcount, 1);
}

static ULONG WINAPI ms_Release(void *self) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  LONG rc = ref_add(&p->refcount, -1);
  if (rc == 0) {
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
  return ((MS_GetEvent_t)VTBL(p->inner)[3])(p->inner, flags, ev);
}

static HRESULT WINAPI ms_BeginGetEvent(void *self, void *cb, void *state) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_BeginGetEvent_t)VTBL(p->inner)[4])(p->inner, cb, state);
}

static HRESULT WINAPI ms_EndGetEvent(void *self, void *res, void **ev) {
  wp_mediasource_proxy_t *p = (wp_mediasource_proxy_t *)self;
  return ((MS_EndGetEvent_t)VTBL(p->inner)[5])(p->inner, res, ev);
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
  (void)self;
  if (attrs) {
    *attrs = NULL;
  }
  return WP_E_NOTIMPL;
}

static HRESULT WINAPI ms_GetStreamAttributes(void *self, DWORD stream_id,
                                             void **attrs) {
  (void)self;
  (void)stream_id;
  if (attrs) {
    *attrs = NULL;
  }
  return WP_E_NOTIMPL;
}

static HRESULT WINAPI ms_SetD3DManager(void *self, void *mgr) {
  (void)self;
  (void)mgr;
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
  void *ex = NULL;
  if (((QI_t)VTBL(obj)[0])(obj, &WP_IID_IMFMediaSourceEx, &ex) >= 0 && ex) {
    ((Release_t)VTBL(ex)[2])(ex);
    return;
  }
  void *ms = NULL;
  if (((QI_t)VTBL(obj)[0])(obj, &WP_IID_IMFMediaSource, &ms) < 0 || !ms) {
    return;
  }
  wp_mediasource_proxy_t *p = calloc(1, sizeof(*p));
  if (!p) {
    ((Release_t)VTBL(ms)[2])(ms);
    return;
  }
  p->vtbl = g_mediasource_vtbl;
  p->refcount = 1;
  p->inner = ms; /* transfers ref from QI */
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

/* --- Export hooks --- */

typedef HRESULT(WINAPI *MFCreateSourceReaderFromByteStream_t)(void *stream,
                                                              void *attrs,
                                                              void **reader);
typedef HRESULT(WINAPI *MFCreateSourceResolver_t)(void **resolver);

static MFCreateSourceReaderFromByteStream_t
    real_MFCreateSourceReaderFromByteStream;
static MFCreateSourceResolver_t real_MFCreateSourceResolver;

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

  char buf[128];
  wsprintfA(buf, "mf_compat: SourceReader=%d SourceResolver=%d",
            sr_hooked ? 1 : 0, res_hooked ? 1 : 0);
  debug_log(buf);
}
