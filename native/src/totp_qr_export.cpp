#include "totp_qr_export.h"

#include <Windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include "gdiplus_encoder.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <stdexcept>
#include <memory>
#include <utility>

#include "../third_party/qrcodegen/qrcodegen.hpp"
#include "paths_util.h"
#include "totp.h"

#pragma comment(lib, "gdiplus.lib")

namespace {

using qrcodegen::QrCode;

// 版式（像素）：每格一个二维码 + 两行标注。模块整数倍缩放，
// 静区 4 模块（QR 规范要求），白底黑码保证扫码对比度。
constexpr int kMargin = 48;
constexpr int kHeaderH = 118;
constexpr int kCellW = 380;
constexpr int kCellH = 452;
constexpr int kQrBox = 340;        // 二维码（含静区）占位边长上限
constexpr int kQuietModules = 4;
constexpr int kMaxCols = 4;
constexpr int kMaxRowsPerPage = 6;  // 每页最多 24 条，图高 ~2.9k px

void EnsureGdiplus() {
  static ULONG_PTR token = 0;
  static bool started = [] {
    Gdiplus::GdiplusStartupInput input;
    return Gdiplus::GdiplusStartup(&token, &input, nullptr) ==
           Gdiplus::Ok;
  }();
  (void)started;
}

std::wstring PagePath(const std::wstring& path, int page, int pages) {
  if (pages <= 1) return path;
  const size_t slash = path.find_last_of(L"\\/");
  const size_t dot = path.find_last_of(L'.');
  const std::wstring suffix = L"_" + std::to_wstring(page + 1);
  if (dot == std::wstring::npos ||
      (slash != std::wstring::npos && dot < slash)) {
    return path + suffix + L".png";
  }
  return path.substr(0, dot) + suffix + path.substr(dot);
}

bool FileExists(const std::wstring& path) {
  return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring DisplayName(const VaultHttpTotp& e) {
  if (!e.issuer.empty() && !e.title.empty() && e.issuer != e.title) {
    return e.issuer + L" · " + e.title;
  }
  return e.title.empty() ? e.issuer : e.title;
}

struct EncodedEntry {
  const VaultHttpTotp* entry = nullptr;
  std::unique_ptr<QrCode> qr;
};

void DrawCenteredEllipsis(Gdiplus::Graphics& g, const std::wstring& text,
                          const Gdiplus::Font& font,
                          const Gdiplus::Brush& brush,
                          const Gdiplus::RectF& rect) {
  Gdiplus::StringFormat fmt;
  fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
  fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
  fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  g.DrawString(text.c_str(), -1, &font, rect, &fmt, &brush);
}

}  // namespace

bool ExportTotpQrPng(const std::vector<VaultHttpTotp>& entries,
                     const std::wstring& path,
                     const std::wstring& source_label,
                     TotpQrExportResult* result) {
  TotpQrExportResult local;
  if (!result) result = &local;
  *result = TotpQrExportResult{};
  if (entries.empty()) {
    result->error = L"没有可导出的验证器。";
    return false;
  }

  // 先全部编码：失败条目收集起来报告，不生成缺条还不自知的图。
  std::vector<EncodedEntry> encoded;
  encoded.reserve(entries.size());
  for (const auto& e : entries) {
    totp::OtpauthEntry oe;
    oe.title = e.title;
    oe.issuer = e.issuer;
    oe.secret = e.secret;
    oe.params = e.params;
    // 密钥须可 Base32 解码且名称非空，否则二维码扫了也导入不了，
    // 计入失败名单而不是冒充成功导出。
    std::vector<BYTE> decoded;
    if (DisplayName(e).empty() ||
        !totp::Base32Decode(oe.secret, &decoded) || decoded.empty()) {
      result->failed_names.push_back(
          DisplayName(e).empty() ? L"（无名称条目）" : DisplayName(e));
      if (!oe.secret.empty()) {
        SecureZeroMemory(oe.secret.data(), oe.secret.size());
      }
      continue;
    }
    if (!decoded.empty()) SecureZeroMemory(decoded.data(), decoded.size());
    std::string uri = totp::BuildOtpauthUri(oe);
    try {
      EncodedEntry item;
      item.entry = &e;
      item.qr = std::make_unique<QrCode>(
          QrCode::encodeText(uri.c_str(), QrCode::Ecc::MEDIUM));
      encoded.push_back(std::move(item));
    } catch (const std::exception&) {
      result->failed_names.push_back(DisplayName(e));
    }
    if (!uri.empty()) SecureZeroMemory(uri.data(), uri.size());
    if (!oe.secret.empty()) {
      SecureZeroMemory(oe.secret.data(), oe.secret.size());
    }
  }
  if (encoded.empty()) {
    result->error = L"全部条目都无法生成二维码（名称或密钥过长）。";
    return false;
  }

  const int total = static_cast<int>(encoded.size());
  // cols 下限 2：单条时图太窄，副标题安全提醒会被裁掉。
  const int cols =
      (std::min)(kMaxCols,
                 (std::max)(2, static_cast<int>(std::ceil(
                                   std::sqrt(static_cast<double>(total))))));
  const int per_page = cols * kMaxRowsPerPage;
  const int pages = (total + per_page - 1) / per_page;

  std::vector<std::wstring> targets;
  for (int p = 0; p < pages; ++p) targets.push_back(PagePath(path, p, pages));
  for (const auto& t : targets) {
    // 保存对话框只确认过 path 本身的覆盖；分页文件已存在时拒绝
    // 静默覆盖，让用户换个文件名。
    if (pages > 1 && FileExists(t)) {
      result->error = L"分页文件已存在，为避免覆盖已取消导出：\n" + t +
                      L"\n请换一个文件名重试。";
      return false;
    }
  }

  EnsureGdiplus();
  CLSID png_clsid{};
  if (GetPngEncoderClsid(&png_clsid) < 0) {
    result->error = L"找不到 PNG 编码器，导出失败。";
    return false;
  }

  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t date_buf[32] = {};
  swprintf_s(date_buf, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);

  Gdiplus::FontFamily yahei(L"Microsoft YaHei");
  const Gdiplus::FontFamily* family = &yahei;
  if (yahei.GetLastStatus() != Gdiplus::Ok) {
    family = Gdiplus::FontFamily::GenericSansSerif();
  }
  Gdiplus::Font font_title(family, 30.0f, Gdiplus::FontStyleBold,
                           Gdiplus::UnitPixel);
  Gdiplus::Font font_sub(family, 20.0f, Gdiplus::FontStyleRegular,
                         Gdiplus::UnitPixel);
  Gdiplus::Font font_issuer(family, 22.0f, Gdiplus::FontStyleBold,
                            Gdiplus::UnitPixel);
  Gdiplus::Font font_name(family, 20.0f, Gdiplus::FontStyleRegular,
                          Gdiplus::UnitPixel);
  Gdiplus::SolidBrush brush_black(Gdiplus::Color(255, 17, 17, 17));
  Gdiplus::SolidBrush brush_gray(Gdiplus::Color(255, 102, 102, 102));
  Gdiplus::SolidBrush brush_white(Gdiplus::Color(255, 255, 255, 255));

  for (int page = 0; page < pages; ++page) {
    const int begin = page * per_page;
    const int count = (std::min)(per_page, total - begin);
    const int rows = (count + cols - 1) / cols;
    const int width = kMargin * 2 + cols * kCellW;
    const int height = kMargin + kHeaderH + rows * kCellH + kMargin;

    Gdiplus::Bitmap bmp(width, height, PixelFormat32bppARGB);
    if (bmp.GetLastStatus() != Gdiplus::Ok) {
      result->error = L"生成图片失败（内存不足）。";
      return false;
    }
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    g.Clear(Gdiplus::Color(255, 255, 255, 255));

    std::wstring title = L"DeskTidy 身份验证器导出";
    if (pages > 1) {
      title += L"（第 " + std::to_wstring(page + 1) + L" / " +
               std::to_wstring(pages) + L" 页）";
    }
    const Gdiplus::RectF title_rect(
        static_cast<Gdiplus::REAL>(kMargin),
        static_cast<Gdiplus::REAL>(kMargin - 8),
        static_cast<Gdiplus::REAL>(width - kMargin * 2), 44.0f);
    Gdiplus::StringFormat left_fmt;
    left_fmt.SetAlignment(Gdiplus::StringAlignmentNear);
    left_fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    left_fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    g.DrawString(title.c_str(), -1, &font_title, title_rect, &left_fmt,
                 &brush_black);

    std::wstring sub = std::wstring(date_buf) + L" · 共 " +
                       std::to_wstring(total) + L" 个账号";
    if (!source_label.empty()) sub += L" · " + source_label;
    sub += L" · 含账号密钥，请妥善保管，不要分享";
    const Gdiplus::RectF sub_rect(
        static_cast<Gdiplus::REAL>(kMargin),
        static_cast<Gdiplus::REAL>(kMargin + 40),
        static_cast<Gdiplus::REAL>(width - kMargin * 2), 34.0f);
    g.DrawString(sub.c_str(), -1, &font_sub, sub_rect, &left_fmt,
                 &brush_gray);

    for (int i = 0; i < count; ++i) {
      const EncodedEntry& item = encoded[static_cast<size_t>(begin + i)];
      const QrCode& qr = *item.qr;
      const int col = i % cols;
      const int row = i / cols;
      const int cell_x = kMargin + col * kCellW;
      const int cell_y = kMargin + kHeaderH + row * kCellH;

      const int modules = qr.getSize() + kQuietModules * 2;
      // 整数倍缩放不模糊；名称极长、模块数多时缩小倍数保证整码
      // 落在格内（典型条目 4–8px/模块）。
      const int scale = (std::max)(1, kQrBox / modules);
      const int qr_px = modules * scale;
      const int qr_x = cell_x + (kCellW - qr_px) / 2;
      const int qr_y = cell_y + 8;
      g.FillRectangle(&brush_white, qr_x, qr_y, qr_px, qr_px);
      for (int y = 0; y < qr.getSize(); ++y) {
        // 横向合并连续黑模块，减少 FillRectangle 次数。
        int x = 0;
        while (x < qr.getSize()) {
          if (!qr.getModule(x, y)) {
            ++x;
            continue;
          }
          const int run_begin = x;
          while (x < qr.getSize() && qr.getModule(x, y)) ++x;
          g.FillRectangle(
              &brush_black,
              qr_x + (run_begin + kQuietModules) * scale,
              qr_y + (y + kQuietModules) * scale,
              (x - run_begin) * scale, scale);
        }
      }

      const int label_y = qr_y + qr_px + 10;
      const VaultHttpTotp& e = *item.entry;
      const std::wstring line1 = e.issuer.empty() ? e.title : e.issuer;
      const std::wstring line2 =
          (e.issuer.empty() || e.title == e.issuer) ? L"" : e.title;
      DrawCenteredEllipsis(
          g, line1, font_issuer, brush_black,
          Gdiplus::RectF(static_cast<Gdiplus::REAL>(cell_x + 8),
                         static_cast<Gdiplus::REAL>(label_y),
                         static_cast<Gdiplus::REAL>(kCellW - 16), 32.0f));
      if (!line2.empty()) {
        DrawCenteredEllipsis(
            g, line2, font_name, brush_gray,
            Gdiplus::RectF(static_cast<Gdiplus::REAL>(cell_x + 8),
                           static_cast<Gdiplus::REAL>(label_y + 34),
                           static_cast<Gdiplus::REAL>(kCellW - 16), 30.0f));
      }
    }

    IStream* mem_stream = nullptr;
    Gdiplus::Status save_st = Gdiplus::GenericError;
    std::string png_bytes;
    if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) &&
        mem_stream) {
      save_st = bmp.Save(mem_stream, &png_clsid, nullptr);
      HGLOBAL hmem = nullptr;
      if (save_st == Gdiplus::Ok &&
          SUCCEEDED(GetHGlobalFromStream(mem_stream, &hmem)) && hmem) {
        const SIZE_T sz = GlobalSize(hmem);
        if (void* ptr = GlobalLock(hmem)) {
          png_bytes.assign(static_cast<const char*>(ptr), sz);
          GlobalUnlock(hmem);
        }
      }
      mem_stream->Release();
    }
    if (save_st != Gdiplus::Ok || png_bytes.empty() ||
        !AtomicWriteUtf8File(targets[static_cast<size_t>(page)], png_bytes,
                             /*keep_bak=*/false, /*restrict_owner=*/true)) {
      if (!png_bytes.empty()) {
        SecureZeroMemory(png_bytes.data(), png_bytes.size());
      }
      result->error = L"保存图片失败：\n" + targets[static_cast<size_t>(page)];
      result->exported = begin;
      return false;
    }
    SecureZeroMemory(png_bytes.data(), png_bytes.size());
    result->files.push_back(targets[static_cast<size_t>(page)]);
  }

  result->ok = true;
  result->exported = total;
  return true;
}
