#include "notes_webview.h"

#include "i18n.h"
#include "ipc_guard.h"
#include "paths_util.h"
#include "ui_theme.h"
#include "webview_guard.h"

#include <objbase.h>
#include <objidl.h>
#include <Shellapi.h>
#include <commdlg.h>
#include <gdiplus.h>
#include <shlwapi.h>
#include <wincrypt.h>
#ifndef interface
#define interface struct
#endif
#include <WebView2.h>
#include <wrl.h>

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shlwapi.lib")

#include <algorithm>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

// Host-window timer for PullMarkdownAsync's timeout (not a wait loop).
constexpr UINT_PTR kAsyncPullTimer = 0x51A1;

int HexNibble(wchar_t c) {
  if (c >= L'0' && c <= L'9') {
    return c - L'0';
  }
  if (c >= L'a' && c <= L'f') {
    return c - L'a' + 10;
  }
  if (c >= L'A' && c <= L'F') {
    return c - L'A' + 10;
  }
  return -1;
}

bool EnsureNotesGdiplus() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) {
      return false;
    }
  }
  return true;
}

bool DecodeDataUrlImage(const std::wstring& data_url,
                        std::vector<BYTE>* out_bytes, bool* is_png) {
  if (!out_bytes) return false;
  out_bytes->clear();
  if (is_png) *is_png = false;
  if (_wcsnicmp(data_url.c_str(), L"data:", 5) != 0) return false;
  const size_t comma = data_url.find(L',');
  if (comma == std::wstring::npos || comma <= 5) return false;
  const std::wstring meta = data_url.substr(5, comma - 5);
  if (meta.find(L";base64") == std::wstring::npos &&
      meta.find(L";BASE64") == std::wstring::npos) {
    return false;
  }
  if (is_png) {
    *is_png = (meta.find(L"image/png") != std::wstring::npos ||
               meta.find(L"IMAGE/PNG") != std::wstring::npos);
  }
  const std::wstring b64w = data_url.substr(comma + 1);
  if (b64w.empty()) return false;
  std::string b64;
  b64.reserve(b64w.size());
  for (wchar_t c : b64w) {
    if (c > 0x20 && c < 0x80) b64.push_back(static_cast<char>(c));
  }
  if (b64.empty()) return false;
  DWORD out_len = 0;
  if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()),
                            CRYPT_STRING_BASE64, nullptr, &out_len, nullptr,
                            nullptr) ||
      out_len == 0) {
    return false;
  }
  out_bytes->resize(out_len);
  if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()),
                            CRYPT_STRING_BASE64, out_bytes->data(), &out_len,
                            nullptr, nullptr)) {
    out_bytes->clear();
    return false;
  }
  out_bytes->resize(out_len);
  return !out_bytes->empty();
}

bool CopyImageBytesToClipboard(HWND host, const std::vector<BYTE>& raw,
                               bool is_png) {
  if (raw.empty() || !EnsureNotesGdiplus()) return false;
  IStream* stm = SHCreateMemStream(raw.data(), static_cast<UINT>(raw.size()));
  if (!stm) return false;
  std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromStream(stm));
  stm->Release();
  if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) return false;
  const UINT w = bmp->GetWidth();
  const UINT h = bmp->GetHeight();
  if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;

  // 生成标准自底向上 32bpp CF_DIB（所有 Windows 软件如微信/钉钉/Word/画图 100% 兼容）。
  Gdiplus::BitmapData bd{};
  Gdiplus::Rect lock_rc(0, 0, static_cast<INT>(w), static_cast<INT>(h));
  if (bmp->LockBits(&lock_rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB,
                    &bd) != Gdiplus::Ok) {
    return false;
  }
  const size_t row_bytes = static_cast<size_t>(w) * 4u;
  const size_t pixel_bytes = row_bytes * static_cast<size_t>(h);
  const size_t dib_bytes = sizeof(BITMAPINFOHEADER) + pixel_bytes;
  HGLOBAL hdib = GlobalAlloc(GMEM_MOVEABLE, dib_bytes);
  if (!hdib) {
    bmp->UnlockBits(&bd);
    return false;
  }
  void* dst_ptr = GlobalLock(hdib);
  if (!dst_ptr) {
    GlobalFree(hdib);
    bmp->UnlockBits(&bd);
    return false;
  }
  auto* bih = static_cast<BITMAPINFOHEADER*>(dst_ptr);
  std::memset(bih, 0, sizeof(BITMAPINFOHEADER));
  bih->biSize = sizeof(BITMAPINFOHEADER);
  bih->biWidth = static_cast<LONG>(w);
  bih->biHeight = static_cast<LONG>(h);  // 正值表示自底向上 DIB，兼容性最好
  bih->biPlanes = 1;
  bih->biBitCount = 32;
  bih->biCompression = BI_RGB;
  bih->biSizeImage = static_cast<DWORD>(pixel_bytes);

  BYTE* dst_pixels = reinterpret_cast<BYTE*>(bih + 1);
  const BYTE* src_base = static_cast<const BYTE*>(bd.Scan0);
  for (UINT y = 0; y < h; ++y) {
    const BYTE* src_row = src_base + static_cast<intptr_t>(h - 1 - y) * bd.Stride;
    BYTE* dst_row = dst_pixels + static_cast<size_t>(y) * row_bytes;
    for (UINT x = 0; x < w; ++x) {
      // 将透明像素与白底合成，避免部分不支持 32bpp alpha 的软件粘贴出黑底。
      const BYTE b = src_row[x * 4 + 0];
      const BYTE g = src_row[x * 4 + 1];
      const BYTE r = src_row[x * 4 + 2];
      const BYTE a = src_row[x * 4 + 3];
      if (a == 255) {
        dst_row[x * 4 + 0] = b;
        dst_row[x * 4 + 1] = g;
        dst_row[x * 4 + 2] = r;
        dst_row[x * 4 + 3] = 255;
      } else {
        const unsigned inv = 255u - a;
        dst_row[x * 4 + 0] = static_cast<BYTE>((b * a + 255u * inv) / 255u);
        dst_row[x * 4 + 1] = static_cast<BYTE>((g * a + 255u * inv) / 255u);
        dst_row[x * 4 + 2] = static_cast<BYTE>((r * a + 255u * inv) / 255u);
        dst_row[x * 4 + 3] = 255;
      }
    }
  }
  GlobalUnlock(hdib);
  bmp->UnlockBits(&bd);

  if (!OpenClipboard(host)) {
    GlobalFree(hdib);
    return false;
  }
  EmptyClipboard();
  bool ok = false;
  if (SetClipboardData(CF_DIB, hdib)) {
    ok = true;
  } else {
    GlobalFree(hdib);
  }
  // 若源数据为 PNG，同时写入 "PNG" 注册格式以保留透明通道供现代应用优先读取。
  if (is_png) {
    const UINT cf_png = RegisterClipboardFormatW(L"PNG");
    if (cf_png) {
      HGLOBAL hpng = GlobalAlloc(GMEM_MOVEABLE, raw.size());
      if (hpng) {
        void* p = GlobalLock(hpng);
        if (p) {
          std::memcpy(p, raw.data(), raw.size());
          GlobalUnlock(hpng);
          if (!SetClipboardData(cf_png, hpng)) {
            GlobalFree(hpng);
          } else {
            ok = true;
          }
        } else {
          GlobalFree(hpng);
        }
      }
    }
  }
  CloseClipboard();
  return ok;
}

std::wstring UrlDecodePath(const std::wstring& path);

bool LoadImageBytesFromMessage(const std::wstring& data_url,
                               const std::wstring& src,
                               const std::wstring& asset_base_dir,
                               std::vector<BYTE>* out_bytes, bool* is_png,
                               std::wstring* suggested_name) {
  if (!out_bytes) return false;
  out_bytes->clear();
  if (is_png) *is_png = false;
  if (suggested_name) suggested_name->clear();

  // 从 src 提取默认文件名（仅用于另存为对话框的初始文件名）
  if (suggested_name && !src.empty() && _wcsnicmp(src.c_str(), L"data:", 5) != 0) {
    std::wstring clean = src;
    const size_t q = clean.find_first_of(L"?#");
    if (q != std::wstring::npos) clean.resize(q);
    clean = UrlDecodePath(clean);
    const size_t slash = clean.find_last_of(L"/\\");
    std::wstring leaf = (slash != std::wstring::npos) ? clean.substr(slash + 1) : clean;
    std::wstring safe;
    for (wchar_t c : leaf) {
      if (c >= 0x20 && c != L'<' && c != L'>' && c != L':' && c != L'"' &&
          c != L'/' && c != L'\\' && c != L'|' && c != L'?' && c != L'*') {
        safe.push_back(c);
      }
    }
    if (!safe.empty()) *suggested_name = safe;
  }

  if (DecodeDataUrlImage(data_url, out_bytes, is_png)) {
    return true;
  }
  if (!src.empty() && !asset_base_dir.empty()) {
    constexpr wchar_t kPrefix[] = L"https://note.assets/";
    if (_wcsnicmp(src.c_str(), kPrefix, wcslen(kPrefix)) == 0) {
      std::wstring rel = src.substr(wcslen(kPrefix));
      const size_t q = rel.find_first_of(L"?#");
      if (q != std::wstring::npos) rel.resize(q);
      rel = UrlDecodePath(rel);
      for (wchar_t& c : rel) {
        if (c == L'/') c = L'\\';
      }
      if (!rel.empty() && rel.find(L"..") == std::wstring::npos) {
        const std::wstring full = JoinPath(asset_base_dir, rel);
        // 统一图片安全门禁：强制图片后缀、真实路径（解开符号链接/联接后）仍在
        // 笔记目录内、且不超过 24MB，防任意文件读取或符号链接逃逸。
        if (ipcguard::ExistingImageWithinDirs(full, {asset_base_dir})) {
          std::ifstream ifs(LongPathForWin32(full),
                            std::ios::binary | std::ios::ate);
          if (ifs.is_open()) {
            const std::streamoff sz = ifs.tellg();
            if (sz > 0 && sz <= 24 * 1024 * 1024) {
              out_bytes->resize(static_cast<size_t>(sz));
              ifs.seekg(0, std::ios::beg);
              ifs.read(reinterpret_cast<char*>(out_bytes->data()), sz);
              if (static_cast<size_t>(ifs.gcount()) == out_bytes->size()) {
                if (is_png) {
                  *is_png = (out_bytes->size() >= 8 &&
                             (*out_bytes)[0] == 0x89 &&
                             (*out_bytes)[1] == 0x50 &&
                             (*out_bytes)[2] == 0x4E &&
                             (*out_bytes)[3] == 0x47);
                }
                return true;
              }
            }
          }
        }
      }
    }
  }
  out_bytes->clear();
  return false;
}

bool SaveImageBytesWithDialog(HWND host, const std::vector<BYTE>& raw,
                              bool is_png, const std::wstring& suggested) {
  if (raw.empty()) return false;
  std::vector<wchar_t> file_buf(32768, L'\0');
  std::wstring name = suggested.empty() ? L"image.png" : suggested;
  if (is_png) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) {
      name += L".png";
    } else {
      const std::wstring ext = name.substr(dot);
      if (_wcsicmp(ext.c_str(), L".png") != 0) {
        name = name.substr(0, dot) + L".png";
      }
    }
  }
  wcsncpy_s(file_buf.data(), file_buf.size(), name.c_str(), _TRUNCATE);

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = host;
  ofn.lpstrFilter =
      L"PNG 图片 (*.png)\0*.png\0JPEG 图片 (*.jpg;*.jpeg)\0*.jpg;*.jpeg\0所有文件 (*.*)\0*.*\0";
  ofn.nFilterIndex = 1;
  ofn.lpstrFile = file_buf.data();
  ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
  ofn.lpstrTitle = L"图片另存为";
  ofn.lpstrDefExt = L"png";
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  if (!GetSaveFileNameW(&ofn)) {
    return false;
  }
  std::ofstream ofs(LongPathForWin32(file_buf.data()),
                    std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) return false;
  ofs.write(reinterpret_cast<const char*>(raw.data()),
            static_cast<std::streamsize>(raw.size()));
  return ofs.good();
}

const wchar_t* MimeForAssetPath(const std::wstring& path) {
  const size_t dot = path.find_last_of(L'.');
  if (dot == std::wstring::npos) {
    return L"application/octet-stream";
  }
  std::wstring ext = path.substr(dot);
  for (auto& c : ext) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  if (ext == L".png") return L"image/png";
  if (ext == L".jpg" || ext == L".jpeg") return L"image/jpeg";
  if (ext == L".gif") return L"image/gif";
  if (ext == L".webp") return L"image/webp";
  if (ext == L".svg") return L"image/svg+xml";
  if (ext == L".bmp") return L"image/bmp";
  if (ext == L".ico") return L"image/x-icon";
  if (ext == L".avif") return L"image/avif";
  return L"application/octet-stream";
}

bool IsSafeRelativeAssetPath(const std::wstring& rel) {
  if (rel.empty() || rel.find(L':') != std::wstring::npos) {
    return false;
  }
  size_t pos = 0;
  while (pos <= rel.size()) {
    size_t sep = rel.find_first_of(L"\\/", pos);
    if (sep == std::wstring::npos) sep = rel.size();
    const std::wstring seg = rel.substr(pos, sep - pos);
    if (seg == L"..") {
      return false;
    }
    if (sep >= rel.size()) break;
    pos = sep + 1;
  }
  return true;
}

ComPtr<IStream> StreamFromBytes(const std::string& bytes) {
  HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes.empty() ? 1 : bytes.size());
  if (!hmem) return nullptr;
  if (!bytes.empty()) {
    void* dst = GlobalLock(hmem);
    if (!dst) {
      GlobalFree(hmem);
      return nullptr;
    }
    memcpy(dst, bytes.data(), bytes.size());
    GlobalUnlock(hmem);
  }
  ComPtr<IStream> stream;
  if (FAILED(CreateStreamOnHGlobal(hmem, TRUE, &stream)) || !stream) {
    GlobalFree(hmem);
    return nullptr;
  }
  if (bytes.empty()) {
    ULARGE_INTEGER zero{};
    stream->SetSize(zero);
  }
  return stream;
}

std::wstring UrlDecodePath(const std::wstring& in) {
  std::string utf8;
  utf8.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == L'%' && i + 2 < in.size()) {
      const int hi = HexNibble(in[i + 1]);
      const int lo = HexNibble(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        utf8.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    // file:/// 路径中 '+' 是合法字面字符，不能按表单规则转为空格。
    if (in[i] <= 0x7F) {
      utf8.push_back(static_cast<char>(in[i]));
    } else if (in[i] >= 0xD800 && in[i] <= 0xDBFF && i + 1 < in.size() &&
               in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
      // 保留 UTF-16 代理对（如 Emoji 路径名），避免拆分成孤立代理项变 U+FFFD。
      utf8 += NarrowUtf8(in.substr(i, 2));
      ++i;
    } else {
      utf8 += NarrowUtf8(std::wstring(1, in[i]));
    }
  }
  return WidenUtf8(utf8);
}

// file:///C:/a/b.md → C:\a\b.md; file://server/share/a.png → \\server\share\a.png
std::wstring PathFromFileUri(const std::wstring& uri) {
  if (uri.size() < 7 || _wcsnicmp(uri.c_str(), L"file:", 5) != 0) {
    return {};
  }
  size_t start = 5;
  size_t slashes = 0;
  while (start < uri.size() && uri[start] == L'/') {
    ++start;
    ++slashes;
  }
  bool is_unc = false;
  // file://localhost/C:/... or file:///C:/...
  if (start < uri.size() && _wcsnicmp(uri.c_str() + start, L"localhost/", 10) == 0) {
    start += 10;
  } else if (slashes == 2 && start < uri.size() &&
             !(start + 1 < uri.size() && uri[start + 1] == L':')) {
    // file://server/share/... (UNC 网络共享路径)
    is_unc = true;
  }
  std::wstring path = uri.substr(start);
  const size_t cut = path.find_first_of(L"?#");
  if (cut != std::wstring::npos) {
    path.resize(cut);
  }
  path = UrlDecodePath(path);
  for (auto& ch : path) {
    if (ch == L'/') {
      ch = L'\\';
    }
  }
  if (is_unc && !path.empty() && path.rfind(L"\\\\", 0) != 0) {
    path = L"\\\\" + path;
  }
  return path;
}

bool IsDeskNoteShellHtmlUri(const std::wstring& uri) {
  std::wstring lower = uri;
  for (auto& ch : lower) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  // file://… or https://app.desknote/… (virtual host mapping).
  if (lower.find(L"https://app.desknote/") == 0 ||
      lower.find(L"http://app.desknote/") == 0) {
    return true;
  }
  return lower.find(L"wysiwyg_native.html") != std::wstring::npos ||
         lower.find(L"viewer_native.html") != std::wstring::npos ||
         lower.find(L"notes_library.html") != std::wstring::npos;
}

std::wstring ParentDir(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return {};
  }
  return path.substr(0, slash);
}

// Bust only when the shell HTML on disk changes — keep Chromium disk cache warm.
std::wstring AssetCacheToken(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    return L"0";
  }
  ULARGE_INTEGER u{};
  u.LowPart = fad.ftLastWriteTime.dwLowDateTime;
  u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
  wchar_t buf[32];
  swprintf_s(buf, L"%llX", static_cast<unsigned long long>(u.QuadPart));
  return buf;
}

std::wstring JsonEscape(const std::wstring& s) {
  std::wstring o;
  o.reserve(s.size() + 8);
  for (wchar_t c : s) {
    switch (c) {
      case L'\\':
        o += L"\\\\";
        break;
      case L'"':
        o += L"\\\"";
        break;
      case L'\b':
        o += L"\\b";
        break;
      case L'\f':
        o += L"\\f";
        break;
      case L'\n':
        o += L"\\n";
        break;
      case L'\r':
        o += L"\\r";
        break;
      case L'\t':
        o += L"\\t";
        break;
      default:
        if (c < 0x20 || c == 0x2028 || c == 0x2029) {
          wchar_t buf[8];
          swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
          o += buf;
        } else {
          o.push_back(c);
        }
        break;
    }
  }
  return o;
}

size_t FindJsonKeyColonW(const std::wstring& json, const wchar_t* key) {
  const std::wstring target = key ? key : L"";
  int depth = 0;
  for (size_t i = 0; i < json.size(); ++i) {
    const wchar_t c = json[i];
    if (c == L'{' || c == L'[') {
      ++depth;
      continue;
    }
    if (c == L'}' || c == L']') {
      if (depth > 0) --depth;
      continue;
    }
    if (c == L'"') {
      const size_t s = i + 1;
      ++i;
      while (i < json.size()) {
        if (json[i] == L'\\' && i + 1 < json.size()) {
          i += 2;
          continue;
        }
        if (json[i] == L'"') {
          break;
        }
        ++i;
      }
      if (i >= json.size()) {
        return std::wstring::npos;
      }
      if (depth == 1 && (i - s) == target.size() &&
          json.compare(s, target.size(), target) == 0) {
        size_t q = i + 1;
        while (q < json.size() &&
               (json[q] == L' ' || json[q] == L'\t' || json[q] == L'\r' ||
                json[q] == L'\n')) {
          ++q;
        }
        if (q < json.size() && json[q] == L':') {
          return q;
        }
      }
    }
  }
  return std::wstring::npos;
}

std::wstring JsonStringField(const std::wstring& json, const wchar_t* key) {
  size_t p = FindJsonKeyColonW(json, key);
  if (p == std::wstring::npos) {
    return {};
  }
  ++p;
  while (p < json.size() && (json[p] == L' ' || json[p] == L'\t' ||
                             json[p] == L'\r' || json[p] == L'\n')) {
    ++p;
  }
  if (p >= json.size() || json[p] != L'"') {
    return {};
  }
  ++p;
  std::wstring v;
  while (p < json.size() && json[p] != L'"') {
    if (json[p] == L'\\' && p + 1 < json.size()) {
      ++p;
      if (json[p] == L'n') {
        v.push_back(L'\n');
      } else if (json[p] == L'r') {
        v.push_back(L'\r');
      } else if (json[p] == L't') {
        v.push_back(L'\t');
      } else if (json[p] == L'b') {
        v.push_back(L'\b');
      } else if (json[p] == L'f') {
        v.push_back(L'\f');
      } else if (json[p] == L'u') {
        if (p + 4 < json.size()) {
          unsigned code = 0;
          bool ok = true;
          for (int k = 1; k <= 4; ++k) {
            const wchar_t hc = json[p + k];
            code <<= 4;
            if (hc >= L'0' && hc <= L'9') {
              code |= static_cast<unsigned>(hc - L'0');
            } else if (hc >= L'a' && hc <= L'f') {
              code |= static_cast<unsigned>(hc - L'a' + 10);
            } else if (hc >= L'A' && hc <= L'F') {
              code |= static_cast<unsigned>(hc - L'A' + 10);
            } else {
              ok = false;
              break;
            }
          }
          if (ok) {
            v.push_back(static_cast<wchar_t>(code));
            p += 4;
          } else {
            v.push_back(L'u');
          }
        } else {
          v.push_back(L'u');
        }
      } else {
        v.push_back(json[p]);
      }
    } else {
      v.push_back(json[p]);
    }
    ++p;
  }
  return v;
}

double JsonDoubleField(const std::wstring& json, const wchar_t* key,
                       double fallback) {
  size_t p = FindJsonKeyColonW(json, key);
  if (p == std::wstring::npos) {
    return fallback;
  }
  ++p;
  while (p < json.size() && (json[p] == L' ' || json[p] == L'\t' ||
                             json[p] == L'\r' || json[p] == L'\n')) {
    ++p;
  }
  if (p >= json.size() ||
      !(json[p] == L'-' || json[p] == L'.' ||
        (json[p] >= L'0' && json[p] <= L'9'))) {
    return fallback;
  }
  return _wtof(json.c_str() + p);
}

bool JsonBoolField(const std::wstring& json, const wchar_t* key, bool fallback) {
  size_t p = FindJsonKeyColonW(json, key);
  if (p == std::wstring::npos) return fallback;
  ++p;
  while (p < json.size() && (json[p] == L' ' || json[p] == L'\t' ||
                             json[p] == L'\r' || json[p] == L'\n')) ++p;
  if (json.compare(p, 4, L"true") == 0) return true;
  if (json.compare(p, 5, L"false") == 0) return false;
  return fallback;
}

bool PathExists(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(LongPathForWin32(path).c_str());
  return attr != INVALID_FILE_ATTRIBUTES;
}

std::wstring FindAsset(const std::wstring& rel) {
  const std::wstring dir = NativeExeDir();
  const std::wstring candidates[] = {
      dir + L"\\assets\\" + rel,
      dir + L"\\..\\assets\\" + rel,
      dir + L"\\..\\..\\assets\\" + rel,
      JoinPath(NativeDataDir(), rel),
  };
  for (const auto& c : candidates) {
    if (PathExists(c)) {
      return c;
    }
  }
  return {};
}

std::wstring FindWysiwygHtml() { return FindAsset(L"md_preview\\wysiwyg_native.html"); }
std::wstring FindViewerHtml() { return FindAsset(L"md_preview\\viewer_native.html"); }
std::wstring FindLibraryHtml() {
  return FindAsset(L"online_notes\\notes_library.html");
}

std::wstring FileUrlFromPath(const std::wstring& path) {
  return webguard::FileUrlFromPath(path);
}

}  // namespace

void NotesWarmWebViewEnv() {
  static bool started = false;
  if (started) {
    return;
  }
  started = true;
  static ComPtr<ICoreWebView2Environment> env_keep;
  const std::wstring udir =
      JoinPath(NativeDataDir(), L"webview2-desknote");
  CreateDirectoryW(NativeDataDir().c_str(), nullptr);
  CreateDirectoryW(udir.c_str(), nullptr);
  CreateCoreWebView2EnvironmentWithOptions(
      nullptr, udir.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (SUCCEEDED(result) && env) {
              env_keep = env;
            }
            return S_OK;
          })
          .Get());
}

bool NotesWebView::Create(HWND parent) {
  parent_ = parent;
  if (!parent_) {
    return false;
  }
  // Idempotent: OpenPaths/Present can re-enter ShowPreviewMode while the
  // WebView2 environment callback is still pending — never create a second host.
  if (host_) {
    return true;
  }
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = NotesWebView::HostProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DeskTidyNativeNotesWeb";
    RegisterClassExW(&wc);
    registered = true;
  }
  RECT rc{};
  GetClientRect(parent_, &rc);
  host_ = CreateWindowExW(0, L"DeskTidyNativeNotesWeb", L"",
                          WS_CHILD | WS_CLIPSIBLINGS, 0, 0, rc.right, rc.bottom,
                          parent_, nullptr, GetModuleHandleW(nullptr), this);
  if (!host_) {
    return false;
  }
  SetWindowLongPtrW(host_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

  // Persistent profile (like Mist dialogs): second launch skips full Edge cold start.
  const std::wstring udir =
      JoinPath(NativeDataDir(), L"webview2-desknote");
  CreateDirectoryW(NativeDataDir().c_str(), nullptr);
  CreateDirectoryW(udir.c_str(), nullptr);

  const HWND host_guard = host_;
  const auto alive = alive_;
  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, udir.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this, host_guard, alive](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (!alive || !*alive || FAILED(result) || !env ||
                !IsWindow(host_guard) ||
                GetWindowLongPtrW(host_guard, GWLP_USERDATA) !=
                    reinterpret_cast<LONG_PTR>(this)) {
              return S_OK;
            }
            ComPtr<ICoreWebView2Environment> env_keep(env);
            env->CreateCoreWebView2Controller(
                host_guard,
                Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [this, host_guard, alive, env_keep](HRESULT result2,
                           ICoreWebView2Controller* controller) -> HRESULT {
                      if (!alive || !*alive) {
                        if (controller) controller->Close();
                        return S_OK;
                      }
                      if (FAILED(result2) || !controller) {
                        return S_OK;
                      }
                      if (!IsWindow(host_guard) ||
                          GetWindowLongPtrW(host_guard, GWLP_USERDATA) !=
                              reinterpret_cast<LONG_PTR>(this)) {
                        controller->Close();
                        return S_OK;
                      }
                      controller_ = controller;
                      controller->AddRef();
                      visible_state_ = -1;
                      has_last_bounds_ = false;
                      last_ww_height_ = -1;
                      // Allow Explorer drops onto the WebView surface; we cancel
                      // the resulting file:// navigation in NavigationStarting
                      // and open/insert via on_external_drop (OLE on parent
                      // alone misses the Chromium child HWND under the cursor).
                      {
                        ComPtr<ICoreWebView2Controller4> c4;
                        if (SUCCEEDED(controller->QueryInterface(
                                IID_PPV_ARGS(&c4))) &&
                            c4) {
                          c4->put_AllowExternalDrop(TRUE);
                        }
                      }
                      // Own find/replace (DeskNote) — Chromium's bottom find
                      // bar was a dead-end UX and TOPMOST find churn could
                      // bury DeskTidy fences under DefView until page switch.
                      {
                        EventRegistrationToken accel_tok{};
                        controller->add_AcceleratorKeyPressed(
                            Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
                                [this, alive](ICoreWebView2Controller* ctrl,
                                              ICoreWebView2AcceleratorKeyPressedEventArgs*
                                                  args) -> HRESULT {
                                  if (!alive || !*alive || !args) {
                                    return S_OK;
                                  }
                                  COREWEBVIEW2_KEY_EVENT_KIND kind =
                                      COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN;
                                  args->get_KeyEventKind(&kind);
                                  if (kind !=
                                          COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN &&
                                      kind !=
                                          COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN) {
                                    return S_OK;
                                  }
                                  UINT key = 0;
                                  args->get_VirtualKey(&key);
                                  COREWEBVIEW2_PHYSICAL_KEY_STATUS status{};
                                  args->get_PhysicalKeyStatus(&status);
                                  if (status.WasKeyDown) {
                                    return S_OK;
                                  }
                                  const bool ctrl_down =
                                      (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                                  const bool shift =
                                      (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                                  if (ctrl_down && (key == 'F' || key == 'H')) {
                                    args->put_Handled(TRUE);
                                    if (on_find) {
                                      on_find(key == 'H');
                                    }
                                    return S_OK;
                                  }
                                  // Ctrl+S / Ctrl+Shift+S — steal from Chromium
                                  // "Save page" so DeskNote Save runs (Typora).
                                  if (ctrl_down && (key == 'S' || key == 's')) {
                                    args->put_Handled(TRUE);
                                    if (shift) {
                                      // Save As is host-menu only; still block
                                      // browser save-as.
                                      if (parent_) {
                                        PostMessageW(parent_, WM_COMMAND, 2102,
                                                     0);
                                      }
                                    } else if (on_save) {
                                      on_save();
                                    } else if (parent_) {
                                      PostMessageW(parent_, WM_COMMAND, 2101, 0);
                                    }
                                    return S_OK;
                                  }
                                  if (key == VK_F3) {
                                    args->put_Handled(TRUE);
                                    if (on_find_again) {
                                      on_find_again(!shift);
                                    } else if (on_find) {
                                      on_find(false);
                                    }
                                    return S_OK;
                                  }
                                  // Ctrl+E toggles the Markdown source view (same
                                  // key as the host accelerator) — handle it here
                                  // so it works while the WebView has focus.
                                  if (ctrl_down && !shift && key == 'E') {
                                    args->put_Handled(TRUE);
                                    if (parent_) {
                                      PostMessageW(parent_, WM_COMMAND, 2135, 0);
                                    }
                                    return S_OK;
                                  }
                                  // Shift+Enter: Toast maps this to Enter (new
                                  // paragraph). Steal the key and soft-break in JS
                                  // (split textblock + pad column — no hardBreak
                                  // node in Toast schema).
                                  if (key == VK_RETURN && shift && !ctrl_down &&
                                      kind_ == Kind::kWysiwyg) {
                                    args->put_Handled(TRUE);
                                    ICoreWebView2* w =
                                        static_cast<ICoreWebView2*>(webview_);
                                    bool release_w = false;
                                    if (!w && ctrl) {
                                      ctrl->get_CoreWebView2(&w);
                                      release_w = (w != nullptr);
                                    }
                                    if (w) {
                                      w->ExecuteScript(
                                          L"try{window.__desknoteSoftBreak&&"
                                          L"window.__desknoteSoftBreak()}"
                                          L"catch(e){}",
                                          nullptr);
                                    }
                                    if (release_w) {
                                      w->Release();
                                    }
                                    return S_OK;
                                  }
                                  return S_OK;
                                })
                                .Get(),
                            &accel_tok);
                        accel_token_ = accel_tok.value;
                      }
                      ICoreWebView2* web = nullptr;
                      if (FAILED(controller->get_CoreWebView2(&web)) || !web) {
                        controller->Close();
                        controller->Release();
                        controller_ = nullptr;
                        return S_OK;
                      }
                      webview_ = web;
                      available_ = true;
                      // Library rail: no Chromium "Reload / Inspect" menu —
                      // notes_library.html owns right-click (Typora / VS Code).
                      webguard::HardenSettings(web);
                      webguard::InstallWindowAndPermissionGuards(web);
                      if (kind_ == Kind::kLibrary) {
                        ICoreWebView2Settings* settings = nullptr;
                        if (SUCCEEDED(web->get_Settings(&settings)) &&
                            settings) {
                          settings->put_AreDefaultContextMenusEnabled(FALSE);
                          settings->Release();
                        }
                      }
                      // https://app.desknote/* → md_preview folder (faster than
                      // file:// for the Toast bundle; keeps disk cache coherent).
                      {
                        ComPtr<ICoreWebView2_3> web3;
                        if (SUCCEEDED(web->QueryInterface(IID_PPV_ARGS(&web3))) &&
                            web3) {
                          const std::wstring html =
                              kind_ == Kind::kViewer
                                  ? FindViewerHtml()
                                  : (kind_ == Kind::kLibrary
                                         ? FindLibraryHtml()
                                         : FindWysiwygHtml());
                          const std::wstring folder = ParentDir(html);
                          if (!folder.empty()) {
                            web3->SetVirtualHostNameToFolderMapping(
                                L"app.desknote", folder.c_str(),
                                COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                          }
                        }
                      }
                      RECT bounds{};
                      GetClientRect(host_, &bounds);
                      controller->put_Bounds(bounds);
                      EventRegistrationToken token{};
                      web->add_WebMessageReceived(
                          Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                              [this, alive](ICoreWebView2*,
                                            ICoreWebView2WebMessageReceivedEventArgs*
                                                args) -> HRESULT {
                                if (!alive || !*alive) {
                                  return S_OK;
                                }
                                std::wstring message;
                                if (webguard::AcceptWebMessage(
                                        args, /*allow_app_desknote=*/true,
                                        /*max_chars=*/64u << 20, &message)) {
                                  OnWebMessage(message);
                                }
                                return S_OK;
                              })
                              .Get(),
                          &token);
                      msg_token_ = token.value;
                      // Explorer drop → WebView2 navigates to file://… — cancel
                      // shell pages stay allowed (wysiwyg_native / viewer_native).
                      EventRegistrationToken start_tok{};
                      web->add_NavigationStarting(
                          Callback<ICoreWebView2NavigationStartingEventHandler>(
                              [this, alive](ICoreWebView2*,
                                            ICoreWebView2NavigationStartingEventArgs*
                                                args) -> HRESULT {
                                if (!alive || !*alive || !args) {
                                  return S_OK;
                                }
                                LPWSTR uri_raw = nullptr;
                                if (FAILED(args->get_Uri(&uri_raw)) ||
                                    !uri_raw) {
                                  return S_OK;
                                }
                                const std::wstring uri(uri_raw);
                                CoTaskMemFree(uri_raw);
                                if (secguard::IsAllowedWebViewNavigation(
                                        uri, /*allow_app_desknote=*/true)) {
                                  // Shell pages navigate freely; a dropped
                                  // local file also arrives as file:/// and
                                  // is distinguished by not being a shell
                                  // page (handled below).
                                  if (!on_external_drop ||
                                      IsDeskNoteShellHtmlUri(uri) ||
                                      _wcsnicmp(uri.c_str(), L"file:", 5) != 0) {
                                    return S_OK;
                                  }
                                  const std::wstring path =
                                      PathFromFileUri(uri);
                                  if (path.empty()) {
                                    return S_OK;
                                  }
                                  args->put_Cancel(TRUE);
                                  on_external_drop(
                                      std::vector<std::wstring>{path});
                                  return S_OK;
                                }
                                // http/https/custom schemes and UNC file:
                                // never navigate the bridge host away;
                                // external links use openExternal.
                                args->put_Cancel(TRUE);
                                return S_OK;
                              })
                              .Get(),
                          &start_tok);
                      nav_token_ = start_tok.value;
                      // If the page scripts fail to post previewReady, still
                      // flush pending markdown once navigation finishes.
                      EventRegistrationToken nav_tok{};
                      web->add_NavigationCompleted(
                          Callback<ICoreWebView2NavigationCompletedEventHandler>(
                              [this, alive](ICoreWebView2*,
                                            ICoreWebView2NavigationCompletedEventArgs*
                                                args) -> HRESULT {
                                if (!alive || !*alive) {
                                  return S_OK;
                                }
                                BOOL ok = FALSE;
                                if (args) {
                                  args->get_IsSuccess(&ok);
                                }
                                if (ok && !ready_) {
                                  OnReady();
                                } else if (ok && ready_ &&
                                           !pending_set_.empty()) {
                                  if (kind_ == Kind::kViewer) {
                                    SetPreview(pending_set_, pending_base_);
                                  } else {
                                    SetMarkdown(pending_set_, pending_base_);
                                  }
                                  pending_set_.clear();
                                  pending_base_.clear();
                                }
                                return S_OK;
                              })
                              .Get(),
                          &nav_tok);
                      complete_token_ = nav_tok.value;
                      // 实时拦截 https://note.assets/* 并按当前 asset_base_dir_ 直接返回文件流。
                      // 彻底避开 SetVirtualHostNameToFolderMapping 仅在下一次导航才生效的 WebView2 限制，
                      // 跨目录切换页签时图片 100% 即时显示且不锁文件夹句柄。
                      web->AddWebResourceRequestedFilter(
                          L"https://note.assets/*",
                          COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                      EventRegistrationToken res_tok{};
                      web->add_WebResourceRequested(
                          Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                              [this, alive, env_keep](
                                  ICoreWebView2*,
                                  ICoreWebView2WebResourceRequestedEventArgs* args)
                                  -> HRESULT {
                                if (!alive || !*alive || !args || !env_keep) {
                                  return S_OK;
                                }
                                ComPtr<ICoreWebView2WebResourceRequest> req;
                                if (FAILED(args->get_Request(&req)) || !req) {
                                  return S_OK;
                                }
                                LPWSTR uri_raw = nullptr;
                                if (FAILED(req->get_Uri(&uri_raw)) || !uri_raw) {
                                  return S_OK;
                                }
                                const std::wstring uri(uri_raw);
                                CoTaskMemFree(uri_raw);
                                const wchar_t* kPrefix = L"https://note.assets/";
                                const size_t kPrefixLen = wcslen(kPrefix);
                                if (_wcsnicmp(uri.c_str(), kPrefix, kPrefixLen) != 0) {
                                  return S_OK;
                                }
                                std::wstring rel = uri.substr(kPrefixLen);
                                const size_t q = rel.find_first_of(L"?#");
                                if (q != std::wstring::npos) {
                                  rel.resize(q);
                                }
                                rel = UrlDecodePath(rel);
                                for (auto& c : rel) {
                                  if (c == L'/') c = L'\\';
                                }
                                while (!rel.empty() && rel.front() == L'\\') {
                                  rel.erase(rel.begin());
                                }
                                auto make_404 = [&]() {
                                  ComPtr<IStream> empty = StreamFromBytes(std::string());
                                  ComPtr<ICoreWebView2WebResourceResponse> resp;
                                  if (SUCCEEDED(env_keep->CreateWebResourceResponse(
                                          empty.Get(), 404, L"Not Found",
                                          L"Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *",
                                          &resp)) &&
                                      resp) {
                                    args->put_Response(resp.Get());
                                  }
                                };
                                if (asset_base_dir_.empty() ||
                                    !IsSafeRelativeAssetPath(rel)) {
                                  make_404();
                                  return S_OK;
                                }
                                const std::wstring full = JoinPath(asset_base_dir_, rel);
                                // 强制图片后缀白名单、真实路径归属校验（防符号链接逃逸）
                                // 与 24MB 大小上限（防恶意大图/非图 OOM）。
                                if (!ipcguard::ExistingImageWithinDirs(
                                        full, {asset_base_dir_})) {
                                  make_404();
                                  return S_OK;
                                }
                                std::ifstream in(LongPathForWin32(full),
                                                 std::ios::binary | std::ios::ate);
                                if (!in) {
                                  make_404();
                                  return S_OK;
                                }
                                const std::streamoff fsz = in.tellg();
                                if (fsz <= 0 || fsz > 24 * 1024 * 1024) {
                                  make_404();
                                  return S_OK;
                                }
                                std::string data(static_cast<size_t>(fsz), '\0');
                                in.seekg(0, std::ios::beg);
                                in.read(data.data(), fsz);
                                data.resize(static_cast<size_t>(in.gcount()));
                                in.close();
                                if (data.empty()) {
                                  make_404();
                                  return S_OK;
                                }
                                ComPtr<IStream> stream = StreamFromBytes(data);
                                if (!stream) {
                                  make_404();
                                  return S_OK;
                                }
                                const std::wstring headers =
                                    std::wstring(L"Content-Type: ") +
                                    MimeForAssetPath(full) +
                                    L"\r\nCache-Control: no-store"
                                    L"\r\nAccess-Control-Allow-Origin: https://app.desknote";
                                ComPtr<ICoreWebView2WebResourceResponse> resp;
                                if (SUCCEEDED(env_keep->CreateWebResourceResponse(
                                        stream.Get(), 200, L"OK", headers.c_str(),
                                        &resp)) &&
                                    resp) {
                                  args->put_Response(resp.Get());
                                }
                                return S_OK;
                              })
                              .Get(),
                          &res_tok);
                      res_token_ = res_tok.value;
                      NavigateHome();
                      return S_OK;
                    })
                    .Get());
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    DestroyWindow(host_);
    host_ = nullptr;
    return false;
  }
  return true;
}

void NotesWebView::NavigateHome() {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web) {
    return;
  }
  std::wstring html;
  std::wstring leaf;
  if (kind_ == Kind::kLibrary) {
    html = FindLibraryHtml();
    leaf = L"notes_library.html";
  } else if (kind_ == Kind::kViewer) {
    html = FindViewerHtml();
    leaf = L"viewer_native.html";
  } else {
    html = FindWysiwygHtml();
    leaf = L"wysiwyg_native.html";
  }
  if (html.empty()) {
    return;
  }
  ready_ = false;
  content_ready_ = false;
  const std::wstring token = AssetCacheToken(html);
  // Prefer virtual host (mapped in Create). Fall back to file:// if mapping
  // failed on older runtimes — still works, just slower cache semantics.
  ComPtr<ICoreWebView2_3> web3;
  if (SUCCEEDED(web->QueryInterface(IID_PPV_ARGS(&web3))) && web3) {
    const std::wstring folder = ParentDir(html);
    if (!folder.empty()) {
      web3->SetVirtualHostNameToFolderMapping(
          L"app.desknote", folder.c_str(),
          COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    }
    const std::wstring url =
        L"https://app.desknote/" + leaf + L"?v=" + token;
    web->Navigate(url.c_str());
    return;
  }
  web->Navigate((FileUrlFromPath(html) + L"?v=" + token).c_str());
}

namespace {
std::wstring JsonEscapeW(const std::wstring& pass) {
  std::wstring esc;
  esc.reserve(pass.size() + 8);
  for (wchar_t c : pass) {
    switch (c) {
      case L'\\':
        esc += L"\\\\";
        break;
      case L'"':
        esc += L"\\\"";
        break;
      case L'\n':
        esc += L"\\n";
        break;
      case L'\r':
        esc += L"\\r";
        break;
      case L'\t':
        esc += L"\\t";
        break;
      default:
        if (c < 0x20 || c == 0x2028 || c == 0x2029) {
          wchar_t buf[8];
          swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
          esc += buf;
        } else {
          esc.push_back(c);
        }
        break;
    }
  }
  return esc;
}
}  // namespace















































































void NotesWebView::PushLibraryData() {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || kind_ != Kind::kLibrary) {
    return;
  }
  const std::wstring& payload =
      pending_library_json_.empty()
          ? L"{\"logged_in\":false,\"online\":[],\"local\":[]}"
          : pending_library_json_;
  // Library face follows the UI theme like the other mist pages.
  web->ExecuteScript(UiThemePushScript().c_str(), nullptr);
  std::wstring script =
      L"(function(){try{var m=" + payload +
      L";if(m&&!m.lang){m.lang='" + WidenUtf8(CurrentLang()) +
      L"';}if(typeof window.applyState==='function'){window.applyState(m);}"
      L"}catch(e){}})();";
  web->ExecuteScript(script.c_str(), nullptr);
  content_ready_ = true;
}

void NotesWebView::PushLibraryState(const std::wstring& state_json) {
  pending_library_json_ = state_json.empty()
                              ? L"{\"logged_in\":false,\"online\":[],\"local\":[]}"
                              : state_json;
  if (kind_ == Kind::kLibrary && ready_ && webview_) {
    PushLibraryData();
  }
}

void NotesWebView::ShowLibrary(const std::wstring& state_json) {
  pending_library_json_ = state_json.empty()
                              ? L"{\"logged_in\":false,\"online\":[],\"local\":[]}"
                              : state_json;
  if (kind_ != Kind::kLibrary || !webview_) {
    kind_ = Kind::kLibrary;
    NavigateHome();
    return;
  }
  if (ready_) {
    PushLibraryData();
    if (on_content_ready) {
      on_content_ready();
    }
  } else {
    NavigateHome();
  }
}

void NotesWebView::ShowWysiwygEditor() {
  if (kind_ == Kind::kWysiwyg && webview_ && ready_) {
    return;
  }
  kind_ = Kind::kWysiwyg;
  NavigateHome();
}

void NotesWebView::OnReady() {
  ready_ = true;
  if (kind_ == Kind::kLibrary) {
    PushLibraryData();
    if (on_content_ready) {
      on_content_ready();
    }
    return;
  }
  // Prefer explicit pending push; else re-push cache. Always call SetMarkdown
  // for WYSIWYG — even "" — so Toast boots (skipping empty left a blank host).
  std::wstring md = pending_set_;
  const std::wstring base =
      pending_base_.empty() ? asset_base_dir_ : pending_base_;
  pending_set_.clear();
  pending_base_.clear();
  if (md.empty()) {
    md = pending_md_;
  }
  if (kind_ == Kind::kViewer) {
    if (!md.empty() || !base.empty()) {
      SetPreview(md, base);
    }
    return;
  }
  SetMarkdown(md, base);
}

bool NotesWebView::SetHandshakeActive() const {
  if (!applying_set_) {
    return false;
  }
  if (applying_set_deadline_ != 0 && GetTickCount64() >= applying_set_deadline_) {
    return false;
  }
  return true;
}

void NotesWebView::OnWebMessage(const std::wstring& json) {
  const std::wstring type = JsonStringField(json, L"type");
  if (type == L"ready" || type == L"previewReady") {
    OnReady();
  } else if (type == L"rendered") {
    // The preview finished rendering the document sent with this token.
    // Ignore replies for older renders — a stale one must not unblock a wait
    // that belongs to the current document.
    const unsigned token =
        static_cast<unsigned>(JsonDoubleField(json, L"token", 0.0));
    if (token != 0 && token == render_token_) {
      render_done_token_ = token;
    }
  } else if (type == L"dirty") {
    const unsigned tok =
        static_cast<unsigned>(JsonDoubleField(json, L"token", 0.0));
    if (render_token_ != 0 && tok != render_token_) {
      return;
    }
    // Source textarea posts real user input with real:true — it must not be
    // swallowed by the post-Save quiet window (only programmatic echoes are).
    const bool real_input = JsonBoolField(json, L"real", false);
    if (SetHandshakeActive() || pulling_md_ ||
        (!real_input && quiet_dirty_until_ != 0 &&
         GetTickCount64() < quiet_dirty_until_)) {
      return;
    }
    if (on_dirty) {
      on_dirty(real_input);
    } else if (on_changed) {
      on_changed();
    }
  } else if (type == L"md" || type == L"changed") {
    const unsigned tok =
        static_cast<unsigned>(JsonDoubleField(json, L"token", 0.0));
    if (render_token_ != 0 && tok != render_token_) {
      // Stale body from a previous tab — never clobber the active note's cache.
      return;
    }
    if (pulling_md_ || SetHandshakeActive()) {
      // Pull owns pending_md_; SetMarkdown owns it until contentReady — a late
      // debounce must not MarkDirty after Ctrl+S (glyph stuck on disc).
      // But do not drop the body outright (AUDIT2/3): it is newer than the
      // pre-pull cache, so stash it — if the pull then times out, the stash
      // is adopted instead of letting the old cache overwrite new input.
      if (pulling_md_ && !SetHandshakeActive()) {
        pull_stash_md_ = JsonStringField(json, L"md");
        pull_stash_valid_ = true;
      }
    } else {
      pending_md_ = JsonStringField(json, L"md");
      ++markdown_rev_;
      got_md_ = true;
      if (type == L"changed" && on_changed) {
        if (quiet_dirty_until_ != 0 &&
            GetTickCount64() < quiet_dirty_until_) {
          // Keep cache fresh, but do not flip the tab disc after Save.
          return;
        }
        on_changed();
      }
    }
  } else if (type == L"caret") {
    if (on_caret) {
      on_caret(static_cast<int>(JsonDoubleField(json, L"line", 0.0)),
               static_cast<int>(JsonDoubleField(json, L"col", 0.0)));
    }
  } else if (type == L"needContent") {
    if (kind_ == Kind::kLibrary) {
      PushLibraryData();
    } else if (on_need_content) {
      on_need_content();
    } else if (!pending_md_.empty()) {
      SetMarkdown(pending_md_, asset_base_dir_);
    }
  } else if (type == L"action" && kind_ == Kind::kLibrary) {
    if (on_library_action) {
      on_library_action(json);
    }
  } else if (type == L"fontPrefs") {
    if (on_font_prefs) {
      const std::wstring face = JsonStringField(json, L"face");
      const int pt = static_cast<int>(JsonDoubleField(json, L"pt", 12.0));
      on_font_prefs(face, pt);
    }
  } else if (type == L"chromeReady") {
    const unsigned tok =
        static_cast<unsigned>(JsonDoubleField(json, L"token", 0.0));
    if (tok != 0 && tok != render_token_) {
      return;
    }
    // Reveal body host; keep applying_set_ until contentReady so an empty
    // Toast `changed` cannot clobber pending_md_ and soft-save wipe the file.
    const bool was_ready = content_ready_;
    content_ready_ = true;
    if (!was_ready && on_content_ready) {
      on_content_ready();
    }
  } else if (type == L"contentReady") {
    const unsigned tok =
        static_cast<unsigned>(JsonDoubleField(json, L"token", 0.0));
    if (tok != 0 && tok != render_token_) {
      // Stale contentReady from an earlier tab switch — keep applying_set_.
      return;
    }
    const bool was_ready = content_ready_;
    content_ready_ = true;
    applying_set_ = false;
    applying_set_deadline_ = 0;
    // Source view is a per-page DOM state; re-assert it after every set so a
    // tab switch that happened while the page was still rendering restores it.
    if (source_mode_ && kind_ == Kind::kWysiwyg) {
      if (auto* w = static_cast<ICoreWebView2*>(webview_)) {
        w->ExecuteScript(
            L"try{if(window.__desknoteSourceMode)window.__desknoteSourceMode(true)}catch(e){}",
            nullptr);
      }
    }
    if (!was_ready && on_content_ready) {
      on_content_ready();
    }
    if (on_document_ready) {
      on_document_ready();
    }
  } else if (type == L"sourceMode" && kind_ == Kind::kWysiwyg) {
    const unsigned tok =
        static_cast<unsigned>(JsonDoubleField(json, L"token", 0.0));
    if (SetHandshakeActive() || (render_token_ != 0 && tok != render_token_)) {
      return;
    }
    const bool on = json.find(L"\"on\":true") != std::wstring::npos ||
                    json.find(L"\"on\": true") != std::wstring::npos;
    if (source_mode_ != on) {
      source_mode_ = on;
      if (on_source_mode_changed) {
        on_source_mode_changed(on);
      }
    }
  } else if (type == L"titleFromSource" && kind_ == Kind::kWysiwyg) {
    const unsigned tok =
        static_cast<unsigned>(JsonDoubleField(json, L"token", 0.0));
    if (SetHandshakeActive() || (render_token_ != 0 && tok != render_token_)) {
      return;
    }
    if (on_title_from_source) {
      const int level =
          static_cast<int>(JsonDoubleField(json, L"level", 1.0));
      on_title_from_source(JsonStringField(json, L"title"),
                           level < 1 ? 1 : (level > 6 ? 6 : level));
    }
  } else if (type == L"scroll") {
    scroll_ratio_ = JsonDoubleField(json, L"ratio", 0.0);
    got_scroll_ = true;
    if (on_scroll) {
      on_scroll(scroll_ratio_);
    }
  } else if (type == L"openExternal") {
    const std::wstring href = JsonStringField(json, L"href");
    if (_wcsnicmp(href.c_str(), L"http://", 7) == 0 ||
        _wcsnicmp(href.c_str(), L"https://", 8) == 0 ||
        _wcsnicmp(href.c_str(), L"mailto:", 7) == 0) {
      ShellExecuteW(nullptr, L"open", href.c_str(), nullptr, nullptr,
                    SW_SHOWNORMAL);
    }
  } else if (type == L"uploadImage") {
    const std::wstring id = JsonStringField(json, L"id");
    const std::wstring name = JsonStringField(json, L"name");
    const std::wstring mime = JsonStringField(json, L"mime");
    const std::wstring data_url = JsonStringField(json, L"dataUrl");
    std::wstring rel_url;
    if (on_upload_image) {
      rel_url = on_upload_image(name, mime, data_url);
    }
    auto* web = static_cast<ICoreWebView2*>(webview_);
    if (web && !id.empty()) {
      const std::wstring base =
          asset_base_dir_.empty() ? std::wstring() : L"https://note.assets/";
      const std::wstring reply = L"{\"type\":\"uploadedImage\",\"id\":\"" +
                                 JsonEscape(id) + L"\",\"url\":\"" +
                                 JsonEscape(rel_url) + L"\",\"baseUrl\":\"" +
                                 JsonEscape(base) + L"\"}";
      web->PostWebMessageAsJson(reply.c_str());
    }
  } else if (type == L"pickImage") {
    if (on_pick_image) {
      on_pick_image();
    }
  } else if (type == L"copyImage") {
    const std::wstring data_url = JsonStringField(json, L"dataUrl");
    const std::wstring src = JsonStringField(json, L"src");
    std::vector<BYTE> bytes;
    bool is_png = false;
    if (LoadImageBytesFromMessage(data_url, src, asset_base_dir_, &bytes,
                                  &is_png, nullptr)) {
      CopyImageBytesToClipboard(host_, bytes, is_png);
    }
  } else if (type == L"saveImage") {
    const std::wstring data_url = JsonStringField(json, L"dataUrl");
    const std::wstring src = JsonStringField(json, L"src");
    std::vector<BYTE> bytes;
    bool is_png = false;
    std::wstring suggested;
    if (LoadImageBytesFromMessage(data_url, src, asset_base_dir_, &bytes,
                                  &is_png, &suggested)) {
      SaveImageBytesWithDialog(host_, bytes, is_png, suggested);
    }
  } else if (type == L"copyText") {
    const std::wstring text = JsonStringField(json, L"text");
    if (!text.empty() && OpenClipboard(host_)) {
      EmptyClipboard();
      const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
      HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
      if (hmem) {
        void* dst = GlobalLock(hmem);
        if (dst) {
          memcpy(dst, text.c_str(), bytes);
          GlobalUnlock(hmem);
          if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
            GlobalFree(hmem);
          }
        } else {
          GlobalFree(hmem);
        }
      }
      CloseClipboard();
    }
  } else if (type == L"contextMenu") {
    if (on_context_menu) {
      POINT pt{};
      GetCursorPos(&pt);
      const bool has_sel = JsonBoolField(json, L"hasSelection", false);
      on_context_menu(pt, has_sel);
    }
  }
}

void NotesWebView::CancelAsyncPull() {
  if (host_) {
    KillTimer(host_, kAsyncPullTimer);
  }
  if (async_pull_pending_) {
    ++pull_seq_;
  }
  async_pull_pending_ = false;
  pulling_md_ = false;
  async_pull_done_ = nullptr;
  async_pull_cache_before_.clear();
  async_pull_expected_head_.clear();
  pull_stash_md_.clear();
  pull_stash_valid_ = false;
}

void NotesWebView::Destroy() {
  // An in-flight async pull must not invoke its callback after teardown.
  CancelAsyncPull();
  if (alive_) {
    *alive_ = false;
  }
  alive_ = std::make_shared<bool>(true);
  // Order matters. The handlers below capture `this` as a bare pointer, so:
  //   1) unregister them while the WebView is still alive,
  //   2) Close() the controller (stops the browser and in-flight callbacks),
  //   3) only then release the interface pointers.
  // Releasing the ICoreWebView2 first (as this used to) left the controller
  // owning a live message pump whose callbacks could still reach us.
  if (webview_) {
    auto* wv = static_cast<ICoreWebView2*>(webview_);
    if (msg_token_ != 0) {
      EventRegistrationToken t{};
      t.value = msg_token_;
      wv->remove_WebMessageReceived(t);
      msg_token_ = 0;
    }
    if (nav_token_ != 0) {
      EventRegistrationToken t{};
      t.value = nav_token_;
      wv->remove_NavigationStarting(t);
      nav_token_ = 0;
    }
    if (complete_token_ != 0) {
      EventRegistrationToken t{};
      t.value = complete_token_;
      wv->remove_NavigationCompleted(t);
      complete_token_ = 0;
    }
    if (res_token_ != 0) {
      EventRegistrationToken t{};
      t.value = res_token_;
      wv->remove_WebResourceRequested(t);
      res_token_ = 0;
    }
  }
  if (controller_) {
    auto* ctrl = static_cast<ICoreWebView2Controller*>(controller_);
    if (accel_token_ != 0) {
      EventRegistrationToken t{};
      t.value = accel_token_;
      ctrl->remove_AcceleratorKeyPressed(t);
      accel_token_ = 0;
    }
    ctrl->Close();
    ctrl->Release();
    controller_ = nullptr;
  }
  if (webview_) {
    static_cast<ICoreWebView2*>(webview_)->Release();
    webview_ = nullptr;
  }
  if (host_) {
    SetWindowLongPtrW(host_, GWLP_USERDATA, 0);
    DestroyWindow(host_);
    host_ = nullptr;
  }
  available_ = false;
  ready_ = false;
  content_ready_ = false;
  source_mode_ = false;
  visible_state_ = -1;
  webguard::ResetSuspendState(suspend_state_);
  has_last_bounds_ = false;
  last_ww_height_ = -1;
}

void NotesWebView::ResumeForHostCall() {
  webguard::ResumeForHostCall(suspend_state_,
                              static_cast<ICoreWebView2*>(webview_));
}

void NotesWebView::Show() {
  if (!host_) {
    return;
  }
  // Resume a hide-suspended page before revealing it; editor content,
  // caret, scroll and library state survive the round trip.
  webguard::ResumeOnShow(suspend_state_,
                         static_cast<ICoreWebView2*>(webview_));
  bool changed = false;
  if (!IsWindowVisible(host_)) {
    ShowWindow(host_, SW_SHOW);
    changed = true;
  }
  if (controller_ && visible_state_ != 1) {
    static_cast<ICoreWebView2Controller*>(controller_)->put_IsVisible(TRUE);
    visible_state_ = 1;
    changed = true;
  }
  if (changed || !has_last_bounds_) {
    Resize();
  }
}

void NotesWebView::Hide() {
  if (host_ && IsWindowVisible(host_)) {
    ShowWindow(host_, SW_HIDE);
  }
  if (controller_ && visible_state_ != 0) {
    static_cast<ICoreWebView2Controller*>(controller_)->put_IsVisible(FALSE);
    visible_state_ = 0;
  }
  // Suspend the hidden page (editor/viewer/library mode switches);
  // Show() resumes. Only a ready page suspends, and any host call
  // into the page resumes it first (ResumeForHostCall), so pulls,
  // pushes and PDF export never stall on a suspended page. A failed
  // suspend leaves it running hidden, as before.
  webguard::SuspendOnHide(
      suspend_state_,
      static_cast<ICoreWebView2Controller*>(controller_),
      static_cast<ICoreWebView2*>(webview_), ready_);
}

void NotesWebView::FocusEditor() {
  if (!host_ || !IsWindow(host_) || !IsWindowVisible(host_)) {
    return;
  }
  SetFocus(host_);
  if (controller_) {
    static_cast<ICoreWebView2Controller*>(controller_)
        ->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  }
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (web && ready_ && kind_ == Kind::kWysiwyg) {
    web->ExecuteScript(
        L"try{if(window.__desknoteFocusEditor)window.__desknoteFocusEditor();"
        L"else{var e=document.querySelector('.ProseMirror');"
        L"if(e&&document.activeElement!==e)e.focus({preventScroll:true});}}catch(ex){}",
        nullptr);
  }
}

void NotesWebView::Resize() {
  // Only sync WebView2 bounds to the host HWND. Parent layout (tabs / sidebar /
  // editor rect) owns host_ geometry via MoveWindow — never fill the whole
  // parent here (that covered DeskNote chrome after opening a .md preview).
  if (!host_) {
    return;
  }
  RECT bounds{};
  GetClientRect(host_, &bounds);
  if (controller_ &&
      (!has_last_bounds_ || !EqualRect(&bounds, &last_bounds_))) {
    static_cast<ICoreWebView2Controller*>(controller_)->put_Bounds(bounds);
    last_bounds_ = bounds;
    has_last_bounds_ = true;
  }
  // Toast WW pane keeps its boot-time pixel height unless we nudge it.
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (web && ready_ && kind_ == Kind::kWysiwyg) {
    const int h = (std::max)(120, static_cast<int>(bounds.bottom - bounds.top));
    if (h == last_ww_height_) {
      return;
    }
    last_ww_height_ = h;
    wchar_t script[160];
    swprintf_s(script,
               L"try{if(window.__desknoteWysiwygResize)__desknoteWysiwygResize(%d);}"
               L"catch(e){}",
               h);
    web->ExecuteScript(script, nullptr);
  }
}

void NotesWebView::EvalScript(const std::wstring& js) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || js.empty()) {
    return;
  }
  web->ExecuteScript(js.c_str(), nullptr);
}

void NotesWebView::InsertImage(const std::wstring& url,
                               const std::wstring& alt,
                               const std::wstring& base_url) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || kind_ != Kind::kWysiwyg || url.empty()) {
    return;
  }
  const std::wstring eff_base =
      !base_url.empty()
          ? base_url
          : (asset_base_dir_.empty() ? std::wstring() : L"https://note.assets/");
  const std::wstring json = L"{\"type\":\"insertImage\",\"url\":\"" +
                            JsonEscape(url) + L"\",\"alt\":\"" +
                            JsonEscape(alt) + L"\",\"baseUrl\":\"" +
                            JsonEscape(eff_base) + L"\"}";
  web->PostWebMessageAsJson(json.c_str());
}

void NotesWebView::ReloadBrokenImages() {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || kind_ != Kind::kWysiwyg) {
    return;
  }
  web->PostWebMessageAsJson(L"{\"type\":\"reloadBrokenImages\"}");
}

void NotesWebView::AckClean() {
  ResumeForHostCall();
  // Cover Toast 150ms debounce + trailing exit-slot + in-flight posts.
  quiet_dirty_until_ = GetTickCount64() + 600;
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || kind_ != Kind::kWysiwyg) {
    return;
  }
  web->PostWebMessageAsJson(L"{\"type\":\"ackClean\"}");
}

void NotesWebView::SetCachedMarkdown(const std::wstring& md,
                                     const std::wstring& base_dir) {
  pending_md_ = md;
  ++markdown_rev_;
  if (!base_dir.empty()) {
    pending_base_ = base_dir;
    SetAssetBaseDir(base_dir);
  }
}

void NotesWebView::BeginDocumentSwitch(const std::wstring& md,
                                       const std::wstring& base_dir) {
  // An in-flight pull belongs to the outgoing document; retire it so its
  // reply cannot overwrite the incoming cache.
  CancelAsyncPull();
  ++render_token_;
  pending_md_ = md;
  ++markdown_rev_;
  if (!base_dir.empty()) {
    pending_base_ = base_dir;
    SetAssetBaseDir(base_dir);
  }
  applying_set_ = true;
  applying_set_deadline_ = GetTickCount64() + 5000;
  content_ready_ = false;
}

void NotesWebView::SetMarkdown(const std::wstring& md,
                               const std::wstring& base_dir) {
  ResumeForHostCall();
  // Retire any async pull from the previous document (see BeginDocumentSwitch).
  CancelAsyncPull();
  // Keep cache coherent so SyncFromWysiwyg / Save can skip PullMarkdown IPC.
  pending_md_ = md;
  ++markdown_rev_;
  applying_set_ = true;
  applying_set_deadline_ = GetTickCount64() + 5000;
  const std::wstring base = SetAssetBaseDir(base_dir);
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_) {
    pending_set_ = md;
    if (!base_dir.empty()) {
      pending_base_ = base_dir;
    }
    // Not painted yet — cache is already the new doc; allow later changed.
    applying_set_ = false;
    applying_set_deadline_ = 0;
    return;
  }
  const std::wstring theme =
      theme_.empty() ? L"light" : theme_;
  ++render_token_;
  const std::wstring json = L"{\"type\":\"set\",\"lang\":\"" +
                            WidenUtf8(CurrentLang()) +
                            L"\",\"theme\":\"" + theme +
                            L"\",\"baseUrl\":\"" + JsonEscape(base) +
                            L"\",\"md\":\"" + JsonEscape(md) +
                            L"\",\"token\":" + std::to_wstring(render_token_) +
                            L",\"source\":" + (source_mode_ ? L"true" : L"false") +
                            L"}";
  web->PostWebMessageAsJson(json.c_str());
}

// Relative image srcs inside the Toast page resolve against
// https://app.desknote/ (the shell folder) and 404. We serve the active note's
// folder dynamically under https://note.assets/ via WebResourceRequested so
// switching tabs across folders takes effect immediately without navigation.
std::wstring NotesWebView::SetAssetBaseDir(const std::wstring& dir) {
  const std::wstring target = dir.empty() ? asset_base_dir_ : dir;
  if (target.empty()) {
    return std::wstring();
  }
  wchar_t canon[MAX_PATH * 4] = {};
  const DWORD n = GetFullPathNameW(target.c_str(), MAX_PATH * 4, canon, nullptr);
  if (n == 0 || n >= MAX_PATH * 4) {
    return asset_base_dir_.empty() ? std::wstring() : L"https://note.assets/";
  }
  const std::wstring full(canon);
  const DWORD attr = GetFileAttributesW(full.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES ||
      (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
    return asset_base_dir_.empty() ? std::wstring() : L"https://note.assets/";
  }
  asset_base_dir_ = full;
  return L"https://note.assets/";
}

void NotesWebView::ClearAssetBaseDir() {
  asset_base_dir_.clear();
}

void NotesWebView::SetPreview(const std::wstring& md,
                              const std::wstring& base_dir) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  const std::wstring base = SetAssetBaseDir(base_dir);
  if (!web || !ready_) {
    pending_set_ = md;
    pending_base_ = base_dir;
    return;
  }
  const std::wstring theme =
      theme_.empty() ? L"light" : theme_;
  // Bump the token so the page's `rendered` reply can be matched to this exact
  // render — a stale reply from a previous document must not unblock the wait.
  ++render_token_;
  render_done_token_ = 0;
  const std::wstring json =
      L"{\"type\":\"set\",\"lang\":\"" + WidenUtf8(CurrentLang()) +
      L"\",\"theme\":\"" + theme + L"\",\"baseUrl\":\"" +
      JsonEscape(base) + L"\",\"md\":\"" + JsonEscape(md) +
      L"\",\"token\":" + std::to_wstring(render_token_) + L"}";
  web->PostWebMessageAsJson(json.c_str());
}

void NotesWebView::SetScrollRatio(double ratio) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_) {
    return;
  }
  if (ratio < 0.0) ratio = 0.0;
  if (ratio > 1.0) ratio = 1.0;
  const int micro = static_cast<int>(ratio * 1000000.0 + 0.5);
  wchar_t buf[64];
  swprintf_s(buf, L"{\"type\":\"scrollTo\",\"ratio\":%d.%06d}",
             micro / 1000000, micro % 1000000);
  web->PostWebMessageAsJson(buf);
}

namespace {
// Peek without removing: a message that must not be dispatched during a
// synchronous wait has to stay in the queue, otherwise the keystroke or click
// is destroyed outright (the user's typing silently disappears).
bool ShouldDeferDuringWait(UINT message, HWND parent, HWND hwnd) {
  return (message >= WM_KEYFIRST && message <= WM_KEYLAST) ||
         (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) ||
         message == WM_COMMAND || message == WM_SYSCOMMAND ||
         message == WM_HOTKEY ||
         (message == WM_TIMER && parent && hwnd == parent);
}

void PumpWebViewWaitMessages(HWND parent) {
  MSG msg{};
  std::vector<MSG> deferred;
  bool deferred_quit = false;
  WPARAM quit_code = 0;
  // 取出延后消息暂存并继续泵出后续 WebView2/COM 回调消息，避免队头阻塞死锁
  int guard = 0;
  while (guard++ < 512 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    if (msg.message == WM_QUIT) {
      deferred_quit = true;
      quit_code = msg.wParam;
      break;
    }
    if (msg.message == WM_CLOSE ||
        ShouldDeferDuringWait(msg.message, parent, msg.hwnd)) {
      // WM_MOUSEMOVE / WM_TIMER 无需全部重放，仅保留关键输入与关闭命令
      if (msg.message != WM_MOUSEMOVE && msg.message != WM_NCMOUSEMOVE &&
          msg.message != WM_TIMER && deferred.size() < 128) {
        deferred.push_back(msg);
      }
      continue;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  for (const auto& d : deferred) {
    if (!d.hwnd || IsWindow(d.hwnd)) {
      PostMessageW(d.hwnd, d.message, d.wParam, d.lParam);
    }
  }
  if (deferred_quit) {
    PostQuitMessage(static_cast<int>(quit_code));
  }
}
}  // namespace

bool NotesWebView::WaitRendered(DWORD timeout_ms) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_) {
    return false;
  }
  if (render_token_ == 0) {
    return false;  // Nothing was pushed yet — caller falls back to a delay.
  }
  const auto alive = alive_;
  const DWORD start = GetTickCount();
  while (alive && *alive && render_done_token_ != render_token_ &&
         GetTickCount() - start < timeout_ms) {
    PumpWebViewWaitMessages(parent_);
    Sleep(5);
  }
  if (!alive || !*alive) {
    return false;
  }
  return render_done_token_ == render_token_;
}

double NotesWebView::RequestScrollRatio(DWORD timeout_ms) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_) {
    return scroll_ratio_;
  }
  const double fallback_ratio = scroll_ratio_;
  const auto alive = alive_;
  got_scroll_ = false;
  web->PostWebMessageAsJson(L"{\"type\":\"getScroll\"}");
  const DWORD start = GetTickCount();
  while (alive && *alive && !got_scroll_ &&
         GetTickCount() - start < timeout_ms) {
    PumpWebViewWaitMessages(parent_);
    Sleep(5);
  }
  if (!alive || !*alive) {
    return fallback_ratio;
  }
  return scroll_ratio_;
}

bool NotesWebView::PrintToPdf(const std::wstring& path, std::wstring* err) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_) {
    if (err) {
      *err = L"预览未就绪";
    }
    return false;
  }
  ComPtr<ICoreWebView2_7> p7;
  const HRESULT qi = web->QueryInterface(IID_ICoreWebView2_7, &p7);
  if (FAILED(qi) || !p7) {
    if (err) {
      *err = L"当前 WebView2 运行时不支持 PDF 导出";
    }
    return false;
  }
  print_done_ = false;
  print_ok_ = false;
  const unsigned seq = ++print_seq_;
  const auto alive = alive_;
  const HRESULT hr = p7->PrintToPdf(
      path.c_str(), nullptr,
      Callback<ICoreWebView2PrintToPdfCompletedHandler>(
          [this, alive, seq](HRESULT errorCode, BOOL result) -> HRESULT {
            if (!alive || !*alive || seq != print_seq_) {
              return S_OK;
            }
            print_done_ = true;
            print_ok_ = SUCCEEDED(errorCode) && result;
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    if (err) {
      *err = L"PrintToPdf 调用失败";
    }
    return false;
  }
  const DWORD start = GetTickCount();
  while (alive && *alive && !print_done_ && GetTickCount() - start < 30000) {
    PumpWebViewWaitMessages(parent_);
    Sleep(10);
  }
  if (!alive || !*alive) {
    if (err) {
      *err = L"窗口已关闭";
    }
    return false;
  }
  // Verify output file exists and is non-empty.
  const DWORD attr = GetFileAttributesW(path.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
    if (err) {
      *err = L"导出文件未生成";
    }
    return false;
  }
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    const ULONGLONG sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) |
                         fad.nFileSizeLow;
    if (sz == 0) {
      if (err) {
        *err = L"导出的 PDF 为空";
      }
      return false;
    }
  }
  if (!print_ok_) {
    if (err) {
      *err = L"PDF 导出未完成";
    }
    return false;
  }
  return true;
}

bool NotesWebView::VisualFind(const std::wstring& what, bool match_case,
                              bool backwards, bool wrap, DWORD timeout_ms) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || kind_ != Kind::kWysiwyg || what.empty()) {
    return false;
  }
  struct FindWait {
    bool done = false;
    bool ok = false;
  };
  // Shared, not stack-captured: if the wait times out and we return, a late
  // ExecuteScript callback must not write into a destroyed stack frame.
  auto wait = std::make_shared<FindWait>();
  const auto alive = alive_;
  const std::wstring script =
      std::wstring(L"(function(){try{return !!window.__desknoteVisualFind(\"") +
      JsonEscape(what) + L"\"," + (match_case ? L"true" : L"false") + L"," +
      (backwards ? L"true" : L"false") + L"," + (wrap ? L"true" : L"false") +
      L");}catch(e){return false;}})()";
  web->ExecuteScript(
      script.c_str(),
      Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
          [wait, alive](HRESULT hr, LPCWSTR result_json) -> HRESULT {
            if (!alive || !*alive) {
              wait->done = true;
              return S_OK;
            }
            if (SUCCEEDED(hr) && result_json && wcscmp(result_json, L"true") == 0) {
              wait->ok = true;
            }
            wait->done = true;
            return S_OK;
          })
          .Get());
  const DWORD start = GetTickCount();
  while (alive && *alive && !wait->done &&
         GetTickCount() - start < (timeout_ms ? timeout_ms : 250)) {
    PumpWebViewWaitMessages(parent_);
    Sleep(5);
  }
  return wait->done && wait->ok;
}

void NotesWebView::ExecCommand(const std::wstring& cmd) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web) return;
  std::wstring msg = L"{\"type\":\"execCommand\",\"command\":\"" + JsonEscape(cmd) + L"\"}";
  web->PostWebMessageAsJson(msg.c_str());
}

void NotesWebView::SetSourceMode(bool on) {
  ResumeForHostCall();
  source_mode_ = on;
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || kind_ != Kind::kWysiwyg) {
    return;
  }
  // ExecuteScript (not PostWebMessage) so this runs in the same ordered queue
  // as the SourceCommand / SourceFind ExecuteScript calls that follow it.
  web->ExecuteScript(
      on ? L"try{if(window.__desknoteSourceMode)window.__desknoteSourceMode(true)}catch(e){}"
         : L"try{if(window.__desknoteSourceMode)window.__desknoteSourceMode(false)}catch(e){}",
      nullptr);
}

void NotesWebView::SourceCommand(const std::wstring& cmd,
                                 const std::wstring& arg_json) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || kind_ != Kind::kWysiwyg) {
    return;
  }
  const std::wstring arg = arg_json.empty() ? L"{}" : arg_json;
  const std::wstring script =
      L"try{if(window.__desknoteSourceCommand)window.__desknoteSourceCommand(\"" +
      JsonEscape(cmd) + L"\"," + arg + L")}catch(e){}";
  web->ExecuteScript(script.c_str(), nullptr);
}

std::wstring NotesWebView::SourceFind(const std::wstring& opts_json,
                                      DWORD timeout_ms) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || kind_ != Kind::kWysiwyg) {
    return L"";
  }
  struct FindWait {
    bool done = false;
    std::wstring result;
  };
  // Shared, not stack-captured: if the wait times out and we return, a late
  // ExecuteScript callback must not write into a destroyed stack frame.
  auto wait = std::make_shared<FindWait>();
  const auto alive = alive_;
  const std::wstring script =
      L"(function(){try{var r=window.__desknoteSourceFind(" +
      (opts_json.empty() ? std::wstring(L"{}") : opts_json) +
      L");return JSON.stringify(r||{});}catch(e){return '';}})()";
  web->ExecuteScript(
      script.c_str(),
      Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
          [wait, alive](HRESULT hr, LPCWSTR result_json) -> HRESULT {
            if (!alive || !*alive) {
              wait->done = true;
              return S_OK;
            }
            if (SUCCEEDED(hr) && result_json) {
              wait->result = result_json;
            }
            wait->done = true;
            return S_OK;
          })
          .Get());
  const DWORD start = GetTickCount();
  while (alive && *alive && !wait->done &&
         GetTickCount() - start < (timeout_ms ? timeout_ms : 250)) {
    PumpWebViewWaitMessages(parent_);
    Sleep(5);
  }
  if (!wait->done) {
    return L"";
  }
  std::wstring raw = std::move(wait->result);
  // ExecuteScript returns a JSON-quoted JS string: unwrap the outer quotes.
  if (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"') {
    std::wstring out;
    out.reserve(raw.size());
    for (size_t i = 1; i + 1 < raw.size(); ++i) {
      wchar_t c = raw[i];
      if (c == L'\\' && i + 2 < raw.size()) {
        const wchar_t n = raw[++i];
        if (n == L'n') out.push_back(L'\n');
        else if (n == L'r') out.push_back(L'\r');
        else if (n == L't') out.push_back(L'\t');
        else if (n == L'b') out.push_back(L'\b');
        else if (n == L'f') out.push_back(L'\f');
        else if (n == L'"') out.push_back(L'"');
        else if (n == L'\\') out.push_back(L'\\');
        else if (n == L'/') out.push_back(L'/');
        else if (n == L'u' && i + 4 < raw.size()) {
          unsigned code = 0;
          bool ok = true;
          for (int k = 1; k <= 4; ++k) {
            const wchar_t h = raw[i + k];
            code <<= 4;
            if (h >= L'0' && h <= L'9') code |= static_cast<unsigned>(h - L'0');
            else if (h >= L'a' && h <= L'f') code |= static_cast<unsigned>(h - L'a' + 10);
            else if (h >= L'A' && h <= L'F') code |= static_cast<unsigned>(h - L'A' + 10);
            else { ok = false; break; }
          }
          if (ok) {
            out.push_back(static_cast<wchar_t>(code));
            i += 4;
          } else {
            out.push_back(n);
          }
        } else {
          out.push_back(n);
        }
      } else {
        out.push_back(c);
      }
    }
    return out;
  }
  return raw;
}

namespace {
std::wstring JsonUnquote(const std::wstring& s) {
  if (s.size() < 2 || s.front() != L'"' || s.back() != L'"') {
    return s;
  }
  std::wstring v;
  v.reserve(s.size());
  for (size_t i = 1; i + 1 < s.size(); ++i) {
    if (s[i] == L'\\' && i + 1 + 1 <= s.size()) {
      ++i;
      switch (s[i]) {
        case L'n':
          v.push_back(L'\n');
          break;
        case L'r':
          v.push_back(L'\r');
          break;
        case L't':
          v.push_back(L'\t');
          break;
        case L'b':
          v.push_back(L'\b');
          break;
        case L'f':
          v.push_back(L'\f');
          break;
        case L'u':
          if (i + 4 < s.size() - 1) {
            unsigned code = 0;
            for (int k = 0; k < 4; ++k) {
              const wchar_t c = s[++i];
              code <<= 4;
              if (c >= L'0' && c <= L'9') {
                code |= static_cast<unsigned>(c - L'0');
              } else if (c >= L'a' && c <= L'f') {
                code |= static_cast<unsigned>(c - L'a' + 10);
              } else if (c >= L'A' && c <= L'F') {
                code |= static_cast<unsigned>(c - L'A' + 10);
              }
            }
            v.push_back(static_cast<wchar_t>(code));
          }
          break;
        default:
          v.push_back(s[i]);
          break;
      }
    } else {
      v.push_back(s[i]);
    }
  }
  return v;
}
}  // namespace

void NotesWebView::AdoptPullStash() {
  if (pull_stash_valid_) {
    pending_md_ = pull_stash_md_;
    ++markdown_rev_;
  }
  pull_stash_md_.clear();
  pull_stash_valid_ = false;
}

void NotesWebView::PullMarkdownAsync(
    DWORD timeout_ms, const std::wstring& expected_first_line,
    std::function<void(bool ok, const std::wstring&)> done) {
  ResumeForHostCall();
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || SetHandshakeActive()) {
    // Not ready / applying a new document: the host cache is authoritative.
    if (done) {
      done(true, pending_md_);
    }
    return;
  }
  if (async_pull_pending_) {
    // Supersede the earlier request: its callback is dropped without firing
    // (the seq bump also makes a late reply for it a no-op). The newer
    // request delivers the fresher body.
    ++pull_seq_;
    async_pull_pending_ = false;
    async_pull_done_ = nullptr;
  }
  const std::wstring cache_before = pending_md_;
  const unsigned expected_token = render_token_;
  const unsigned seq = ++pull_seq_;
  got_md_ = false;
  pulling_md_ = true;
  pull_stash_md_.clear();
  pull_stash_valid_ = false;
  async_pull_pending_ = true;
  async_pull_cache_before_ = cache_before;
  async_pull_expected_head_ = expected_first_line;
  async_pull_done_ = std::move(done);
  if (host_) {
    KillTimer(host_, kAsyncPullTimer);
    SetTimer(host_, kAsyncPullTimer, timeout_ms ? timeout_ms : 250, nullptr);
  }
  const auto alive = alive_;
  web->ExecuteScript(
      L"(function(){try{if(window.__desknoteWysiwygGetTokenized){"
      L"return JSON.stringify(window.__desknoteWysiwygGetTokenized());}"
      L"return (window.__desknoteWysiwygGet?window.__desknoteWysiwygGet():'');"
      L"}catch(e){return '';}})()",
      Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
          [this, alive, seq, expected_token](
              HRESULT hr, LPCWSTR result_json) -> HRESULT {
            if (!alive || !*alive || seq != pull_seq_ ||
                !async_pull_pending_) {
              return S_OK;
            }
            if (host_) {
              KillTimer(host_, kAsyncPullTimer);
            }
            async_pull_pending_ = false;
            pulling_md_ = false;
            std::wstring pulled;
            bool have_pulled = false;
            bool token_validated = false;
            if (render_token_ == expected_token && SUCCEEDED(hr) && result_json) {
              const std::wstring raw(result_json);
              if (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"') {
                const std::wstring unq = JsonUnquote(raw);
                if (!unq.empty() && unq.front() == L'{') {
                  const unsigned tok = static_cast<unsigned>(
                      JsonDoubleField(unq, L"token", 0.0));
                  if (expected_token == 0 || tok == expected_token) {
                    pulled = JsonStringField(unq, L"md");
                    have_pulled = true;
                    token_validated =
                        (expected_token != 0 && tok == expected_token);
                  }
                } else if (expected_token == 0) {
                  pulled = unq;
                  have_pulled = true;
                }
              }
            }
            std::wstring result = async_pull_cache_before_;
            bool ok = false;
            if (have_pulled) {
              // Same stale-document guard as the synchronous PullMarkdown:
              // a previous tab's DOM must never be saved under this note.
              // A token-validated reply is this document, so skip the guard
              // (it would reject a legitimate edit to line 1 / the H1).
              bool accept = true;
              const std::wstring& cache_before = async_pull_cache_before_;
              const std::wstring& expected_first_line =
                  async_pull_expected_head_;
              if (!token_validated && !expected_first_line.empty() &&
                  !cache_before.empty()) {
                auto first_line = [](const std::wstring& s) {
                  const size_t e = s.find_first_of(L"\r\n");
                  return e == std::wstring::npos ? s : s.substr(0, e);
                };
                const std::wstring expected_head =
                    first_line(expected_first_line);
                const std::wstring pulled_head = first_line(pulled);
                const std::wstring cached_head = first_line(cache_before);
                const bool has_heading =
                    expected_head.size() >= 2 && expected_head[0] == L'#' &&
                    expected_head[1] == L' ';
                if (has_heading && !pulled_head.empty() &&
                    pulled_head != cached_head &&
                    pulled_head != expected_head) {
                  accept = false;
                }
              }
              if (accept) {
                result = pulled;
                pending_md_ = pulled;
                ++markdown_rev_;
                ok = true;
              }
            }
            if (!ok) {
              // Script failure / stale reply / guard rejection: the cache
              // may miss the last input. Adopt any newer stashed `changed`
              // body and report failure so Save aborts instead of marking
              // the note saved from the old cache (AUDIT2/3).
              AdoptPullStash();
              result = pending_md_;
            } else {
              pull_stash_md_.clear();
              pull_stash_valid_ = false;
            }
            async_pull_cache_before_.clear();
            async_pull_expected_head_.clear();
            auto done = std::move(async_pull_done_);
            async_pull_done_ = nullptr;
            if (done) {
              done(ok, result);
            }
            return S_OK;
          })
          .Get());
}

NotesWebView::PullResult NotesWebView::PullMarkdownChecked(
    DWORD timeout_ms, const std::wstring& expected_first_line) {
  // A synchronous pull owns pending_md_/pulling_md_ now; retire any async one.
  // Its owner (e.g. SaveAsync) still needs its continuation to run — dropping
  // it would silently lose the save — so deliver the synchronous pull's result
  // to the superseded callback instead of discarding it.
  std::function<void(bool ok, const std::wstring&)> superseded;
  if (async_pull_pending_) {
    superseded = std::move(async_pull_done_);
  }
  const auto alive = alive_;
  CancelAsyncPull();
  const PullResult result = PullMarkdownSync(timeout_ms, expected_first_line);
  if (superseded && alive && *alive) {
    superseded(result.ok, result.md);
  }
  return result;
}

std::wstring NotesWebView::PullMarkdown(
    DWORD timeout_ms, const std::wstring& expected_first_line) {
  return PullMarkdownChecked(timeout_ms, expected_first_line).md;
}

NotesWebView::PullResult NotesWebView::PullMarkdownSync(
    DWORD timeout_ms, const std::wstring& expected_first_line) {
  ResumeForHostCall();
  // Snapshot by value: callers pass CachedMarkdown(), a reference to
  // pending_md_. ExecuteScript below overwrites pending_md_ before the
  // stale-document guard runs, so reading the parameter there would compare
  // the pulled body with itself and never reject anything.
  const std::wstring expected_head_snapshot = expected_first_line;
  auto* web = static_cast<ICoreWebView2*>(webview_);
  if (!web || !ready_ || SetHandshakeActive()) {
    // WebView is not ready or is still applying a new document: its live DOM
    // may still belong to the previous tab, so return the authoritative host cache.
    return PullResult{true, pending_md_};
  }
  const std::wstring cache_before = pending_md_;
  const unsigned expected_token = render_token_;
  got_md_ = false;
  auto token_validated = std::make_shared<bool>(false);
  // True only when the page actually answered for this document. Timeout,
  // script failure and stale-token replies leave it false so the caller
  // can abort instead of saving the old cache (AUDIT2/3).
  auto answered = std::make_shared<bool>(false);
  pulling_md_ = true;
  pull_stash_md_.clear();
  pull_stash_valid_ = false;
  const unsigned seq = ++pull_seq_;
  const auto alive = alive_;
  // Token-tagged pull: verify the returned markdown belongs to expected_token
  // so a previous tab's DOM can never be saved under the current note's id/path.
  web->ExecuteScript(
      L"(function(){try{if(window.__desknoteWysiwygGetTokenized){"
      L"return JSON.stringify(window.__desknoteWysiwygGetTokenized());}"
      L"return (window.__desknoteWysiwygGet?window.__desknoteWysiwygGet():'');"
      L"}catch(e){return '';}})()",
      Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
          [this, alive, seq, expected_token, token_validated, answered](
              HRESULT hr, LPCWSTR result_json) -> HRESULT {
            if (!alive || !*alive || seq != pull_seq_) {
              return S_OK;
            }
            // Document switched under us (tab switch / SetMarkdown): the reply
            // belongs to the old DOM; never write it into the new document.
            // got_md_ ends the wait but `answered` stays false: this is a
            // failed pull, not a body the caller may save.
            if (render_token_ != expected_token) {
              got_md_ = true;
              return S_OK;
            }
            if (SUCCEEDED(hr) && result_json) {
              const std::wstring raw(result_json);
              if (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"') {
                const std::wstring unq = JsonUnquote(raw);
                if (!unq.empty() && unq.front() == L'{') {
                  const unsigned tok = static_cast<unsigned>(
                      JsonDoubleField(unq, L"token", 0.0));
                  if (expected_token == 0 || tok == expected_token) {
                    pending_md_ = JsonStringField(unq, L"md");
                    ++markdown_rev_;
                    *answered = true;
                    *token_validated =
                        (expected_token != 0 && tok == expected_token);
                  }
                } else if (expected_token == 0) {
                  pending_md_ = unq;
                  ++markdown_rev_;
                  *answered = true;
                }
              }
            }
            got_md_ = true;
            return S_OK;
          })
          .Get());
  const DWORD start = GetTickCount();
  while (alive && *alive && !got_md_ && GetTickCount() - start < timeout_ms) {
    PumpWebViewWaitMessages(parent_);
    Sleep(5);
  }
  if (!alive || !*alive) {
    return PullResult{false, cache_before};
  }
  // Stop waiting (reply or timeout): invalidate the sequence so a late reply
  // that lands after we return cannot overwrite pending_md_ behind our back.
  ++pull_seq_;
  pulling_md_ = false;
  if (!*answered) {
    // Timeout / script failure / stale reply: pending_md_ still holds the
    // pre-pull cache, which may miss the last input. Adopt any newer
    // stashed `changed` body and report failure (AUDIT2/3).
    AdoptPullStash();
    return PullResult{false, pending_md_};
  }
  pull_stash_md_.clear();
  pull_stash_valid_ = false;
  // Stale-document guard: the WebView renders asynchronously on tab switch. A
  // pull can therefore return the previous note's body while path_/title are
  // already the current note — that cross-writes one note's content into
  // another (title stays correct, body is wrong). If the caller told us which
  // first line to expect and the pulled body has a different non-empty first
  // line, reject it and keep the host cache instead.
  // A token-validated reply is proven to come from this document, so the
  // heading guard (meant for a stale previous-tab DOM) must not reject a
  // legitimate edit to line 1 (e.g. editing the H1 in the source view).
  if (!*token_validated && !expected_head_snapshot.empty() &&
      !cache_before.empty()) {
    auto first_line = [](const std::wstring& s) {
      const size_t e = s.find_first_of(L"\r\n");
      return e == std::wstring::npos ? s : s.substr(0, e);
    };
    const std::wstring expected_head = first_line(expected_head_snapshot);
    const std::wstring pulled_head = first_line(pending_md_);
    const std::wstring cached_head = first_line(cache_before);
    // Reject a pull whose first line matches neither the host cache nor the
    // caller's expected ATX heading: this is a stale document from before a tab
    // switch, which would otherwise be saved under the current note's id.
    // Body-only notes (no leading "# " heading) allow editing line 1 freely.
    const bool has_heading =
        expected_head.size() >= 2 && expected_head[0] == L'#' &&
        expected_head[1] == L' ';
    if (has_heading && !pulled_head.empty() && pulled_head != cached_head &&
        pulled_head != expected_head) {
      pending_md_ = cache_before;
      ++markdown_rev_;
      // Rejected as a stale document: the cache is not proven current, so
      // a save must abort rather than mark the note saved from it.
      return PullResult{false, pending_md_};
    }
  }
  return PullResult{true, pending_md_};
}

LRESULT CALLBACK NotesWebView::HostProc(HWND hwnd, UINT msg, WPARAM wparam,
                                        LPARAM lparam) {
  NotesWebView* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<NotesWebView*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) {
      self->host_ = hwnd;
    }
  } else {
    self =
        reinterpret_cast<NotesWebView*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_NCDESTROY) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleHost(msg, wparam, lparam);
}

LRESULT NotesWebView::HandleHost(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_SIZE) {
    Resize();
    return 0;
  }
  if (msg == WM_TIMER && wparam == kAsyncPullTimer) {
    KillTimer(host_, kAsyncPullTimer);
    if (async_pull_pending_) {
      // Reply never arrived (AUDIT2/3 pull 超时): invalidate the in-flight
      // pull sequence, adopt any newer stashed `changed` body, and report
      // failure — the caller must not save/mark-clean from the old cache.
      ++pull_seq_;
      async_pull_pending_ = false;
      pulling_md_ = false;
      AdoptPullStash();
      auto done = std::move(async_pull_done_);
      async_pull_done_ = nullptr;
      async_pull_cache_before_.clear();
      async_pull_expected_head_.clear();
      if (done) {
        done(false, pending_md_);
      }
    }
    return 0;
  }
  if (msg == WM_DROPFILES && parent_) {
    return SendMessageW(parent_, WM_DROPFILES, wparam, lparam);
  }
  if (msg == WM_DESTROY) {
    host_ = nullptr;
    if (controller_ || webview_) {
      Destroy();
    }
    return 0;
  }
  return DefWindowProcW(host_, msg, wparam, lparam);
}
