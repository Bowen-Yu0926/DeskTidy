#pragma once

// Shared GDI+ image-encoder CLSID lookup. Previously copy-pasted into
// app / capture_overlay / pinned_image / snapshot / tools_misc /
// totp_qr_export (notes_window keeps its own copy for now).
// Header-only: every consumer already links gdiplus.

#include <Windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <cstdlib>
#include <cwchar>
#include <mutex>

// Index of the encoder for `format` (e.g. L"image/png"), or -1 when the
// encoder is missing / GDI+ is not started. Callers only test the sign.
inline int GetGdiplusEncoderClsid(const wchar_t* format, CLSID* clsid) {
  if (!format || !clsid) {
    return -1;
  }
  UINT num = 0;
  UINT size = 0;
  Gdiplus::GetImageEncodersSize(&num, &size);
  if (size == 0) {
    return -1;
  }
  auto* info = static_cast<Gdiplus::ImageCodecInfo*>(std::malloc(size));
  if (!info) {
    return -1;
  }
  int found = -1;
  if (Gdiplus::GetImageEncoders(num, size, info) == Gdiplus::Ok) {
    for (UINT i = 0; i < num; ++i) {
      if (std::wcscmp(info[i].MimeType, format) == 0) {
        *clsid = info[i].Clsid;
        found = static_cast<int>(i);
        break;
      }
    }
  }
  std::free(info);
  return found;
}

// PNG encoder CLSID, enumerated once per process (snapshot thumbnails
// convert many icons; the uncached lookup mallocs + enumerates per call).
// Returns 0 on success, -1 when no PNG encoder is available.
inline int GetPngEncoderClsid(CLSID* clsid) {
  if (!clsid) {
    return -1;
  }
  static CLSID cached{};
  static std::once_flag once;
  std::call_once(once, []() {
    CLSID found{};
    if (GetGdiplusEncoderClsid(L"image/png", &found) >= 0) {
      cached = found;
    }
  });
  if (cached == CLSID{}) {
    return -1;
  }
  *clsid = cached;
  return 0;
}
