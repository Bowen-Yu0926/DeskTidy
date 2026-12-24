#include "dynamic_island.h"

#include "desktop_dblclick.h"
#include "desktop_shell.h"
#include "display_geom.h"
#include "fence_style.h"
#include "i18n.h"
#include "paths_util.h"
#include "theme_surface.h"

#include <Shellapi.h>
#include <Windowsx.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace {

constexpr wchar_t kIslandClass[] = L"DeskTidyNativeDynamicIsland";
constexpr UINT_PTR kTimerIslandAnim = 9401;
constexpr UINT_PTR kTimerIslandClock = 9402;
constexpr UINT_PTR kTimerIslandCollapse = 9403;

constexpr int kPeekW = 24;
constexpr int kExpandW = 140;
constexpr int kEdgeMargin = 6;
constexpr int kHeaderH = 44;
constexpr int kRowH = 30;
constexpr int kRowGap = 4;
constexpr int kPadX = 10;
constexpr int kPadY = 10;
constexpr int kSepGap = 12;
// 柔和投影边距（A 精修克制）：岛窗外扩一圈透明边距承载投影，视觉岛体
// 几何/命中槽位/展开动画不变（槽位与绘制统一偏移边距，边距区
// HTTRANSPARENT 不吃点击）。投影向左下偏移（岛贴右缘，右侧只留发丝
// 余量），故左边距最宽。anchor_y_ 语义 = 视觉岛体顶边，与旧版一致。
constexpr int kShadowL = 18;
constexpr int kShadowR = 6;
constexpr int kShadowT = 12;
constexpr int kShadowB = 20;

void EnsureGdiplusIsland() {
  static ULONG_PTR token = 0;
  if (!token) {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
  }
}

// ---- 预设派生小工具（与 pet_window Dock 的 CrColor/BlendCr 同口径） ----
Gdiplus::Color CrColor(COLORREF cr, BYTE alpha) {
  return Gdiplus::Color(alpha, GetRValue(cr), GetGValue(cr), GetBValue(cr));
}

// a 向 b 混合 t（0=a，1=b）。
Gdiplus::Color BlendCr(COLORREF a, COLORREF b, float t, BYTE alpha) {
  auto ch = [t](int x, int y) {
    return static_cast<BYTE>(x + (y - x) * t + 0.5f);
  };
  return Gdiplus::Color(alpha, ch(GetRValue(a), GetRValue(b)),
                        ch(GetGValue(a), GetGValue(b)),
                        ch(GetBValue(a), GetBValue(b)));
}

// ARGB DWORD（预设 plate/shadow 字段）→ Gdiplus::Color，可覆盖 alpha。
Gdiplus::Color ArgbColor(DWORD argb) {
  return Gdiplus::Color(static_cast<BYTE>(argb >> 24),
                        static_cast<BYTE>(argb >> 16),
                        static_cast<BYTE>(argb >> 8),
                        static_cast<BYTE>(argb));
}

void AddRoundRectPath(Gdiplus::GraphicsPath* p, float x, float y, float w,
                      float h, float r) {
  p->Reset();
  const float rad = (std::min)(r, (std::min)(w, h) * 0.5f);
  const float d = rad * 2.f;
  p->AddArc(x, y, d, d, 180.f, 90.f);
  p->AddArc(x + w - d, y, d, d, 270.f, 90.f);
  p->AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
  p->AddArc(x, y + h - d, d, d, 90.f, 90.f);
  p->CloseFigure();
}

// 分层扩散柔影（气泡簇 shadow_pill 同技法）：逐层外扩圆角矩形叠加
// 模拟高斯模糊，peak 为贴体峰值 alpha，ink 只取 RGB。
void SoftShadow(Gdiplus::Graphics& g, float x, float y, float w, float h,
                float rad, Gdiplus::Color ink, int peak, float expand,
                float dy, float dx) {
  static const float kFrac[5] = {1.f, 0.75f, 0.5f, 0.3f, 0.12f};
  static const float kAlpha[5] = {0.12f, 0.18f, 0.26f, 0.36f, 0.48f};
  for (int i = 0; i < 5; ++i) {
    const float ex = expand * kFrac[i];
    Gdiplus::GraphicsPath path;
    AddRoundRectPath(&path, x - ex + dx, y - ex + dy, w + ex * 2.f,
                     h + ex * 2.f, rad + ex);
    const int a = static_cast<int>(peak * kAlpha[i] + 0.5f);
    Gdiplus::SolidBrush br(Gdiplus::Color(
        static_cast<BYTE>((std::max)(0, (std::min)(255, a))), ink.GetR(),
        ink.GetG(), ink.GetB()));
    g.FillPath(&br, &path);
  }
}

// 顶部镜面高光椭圆（径向渐变中心亮、边缘透），调用方先 clip 到岛体/
// 胶囊路径。frac = 高光椭圆纵深占高度比。
void GlossTop(Gdiplus::Graphics& g, float x, float y, float w, float h,
              int strength, float frac) {
  if (strength <= 0) return;
  Gdiplus::GraphicsPath ellipse;
  ellipse.AddEllipse(x + w * 0.06f, y - h * frac * 0.72f, w * 0.88f,
                     h * frac * 1.72f);
  Gdiplus::PathGradientBrush pgb(&ellipse);
  pgb.SetCenterPoint(Gdiplus::PointF(x + w * 0.5f, y + h * frac * 0.14f));
  pgb.SetCenterColor(Gdiplus::Color(
      static_cast<BYTE>((std::max)(0, (std::min)(255, strength))), 255, 255,
      255));
  Gdiplus::Color surround[1] = {Gdiplus::Color(0, 255, 255, 255)};
  INT count = 1;
  pgb.SetSurroundColors(surround, &count);
  g.FillPath(&pgb, &ellipse);
}

// 饰品 PNG（native/assets/ornaments/<stem>_<tier>.png，与分区同约定：
// 琉璃 stem glass/liquid_glass 双探，缺失返回 nullptr 走矢量徽记回退，
// 未命中最多 10s 重探一次）。进程级缓存，岛只读不持有。
Gdiplus::Bitmap* IslandOrnament(const char* stem, int box_px) {
  if (!stem || !*stem || box_px <= 0) return nullptr;
  const int tier = box_px <= 36 ? 30 : (box_px <= 72 ? 60 : 90);
  struct Entry {
    Gdiplus::Bitmap* bmp = nullptr;
    DWORD probed_tick = 0;
  };
  static std::unordered_map<std::string, Entry> cache;
  const std::string key = std::string(stem) + "_" + std::to_string(tier);
  const DWORD now = GetTickCount();
  const auto it = cache.find(key);
  if (it != cache.end() &&
      (it->second.bmp || now - it->second.probed_tick < 10000)) {
    return it->second.bmp;
  }
  const std::string stems[2] = {stem,
                                std::string(stem) == "glass" ? "liquid_glass"
                                                             : stem};
  const int tiers[3] = {tier, tier == 90 ? 60 : 90, 30};
  Gdiplus::Bitmap* found = nullptr;
  const std::wstring exe = NativeExeDir();
  for (int t = 0; t < 3 && !found; ++t) {
    if (t > 0 && tiers[t] == tier) continue;
    for (int si = 0; si < 2 && !found; ++si) {
      if (si > 0 && stems[si] == stems[0]) continue;
      const std::wstring leaf = L"ornaments\\" + WidenUtf8(stems[si]) + L"_" +
                                std::to_wstring(tiers[t]) + L".png";
      const std::wstring candidates[] = {
          JoinPath(exe, L"assets\\" + leaf),
          JoinPath(exe, L"..\\assets\\" + leaf),
          JoinPath(exe, L"..\\..\\assets\\" + leaf),
          JoinPath(exe, L"native\\assets\\" + leaf),
      };
      for (const auto& path : candidates) {
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
          continue;
        }
        auto* bmp = new Gdiplus::Bitmap(path.c_str());
        if (bmp->GetLastStatus() == Gdiplus::Ok && bmp->GetWidth() > 0) {
          found = bmp;
          break;
        }
        delete bmp;
      }
    }
  }
  Entry& e = cache[key];
  if (e.bmp && e.bmp != found) delete e.bmp;
  e.bmp = found;
  e.probed_tick = now;
  return found;
}

// 饰品等比装入 box 方框居中绘制（资产自带透明边，按可见内容不裁切）。
void DrawOrnamentFit(Gdiplus::Graphics& g, Gdiplus::Bitmap* bmp, float cx,
                     float cy, float box) {
  const float iw = static_cast<float>(bmp->GetWidth());
  const float ih = static_cast<float>(bmp->GetHeight());
  if (iw <= 0 || ih <= 0) return;
  const float s = box / (std::max)(iw, ih);
  const float dw = iw * s;
  const float dh = ih * s;
  const Gdiplus::InterpolationMode old = g.GetInterpolationMode();
  g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
  g.DrawImage(bmp, Gdiplus::RectF(cx - dw * 0.5f, cy - dh * 0.5f, dw, dh));
  g.SetInterpolationMode(old);
}

// 文件夹线框图标，box 边长 isz 左上角 (x,y)（与气泡簇同形）。
void DrawFolderIcon(Gdiplus::Graphics& g, float x, float y, float isz,
                    Gdiplus::Color color, float pen_w) {
  Gdiplus::Pen pen(color, pen_w);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  const Gdiplus::PointF pts[6] = {
      {x, y + isz * 0.22f},
      {x + isz * 0.38f, y + isz * 0.22f},
      {x + isz * 0.50f, y + isz * 0.36f},
      {x + isz, y + isz * 0.36f},
      {x + isz, y + isz * 0.88f},
      {x, y + isz * 0.88f},
  };
  g.DrawPolygon(&pen, pts, 6);
}

// 工具线框图标，12px 设计盒左上角 (x,y)，k = 盒缩放（DPI）。
// 形态按 A 效果图：笔记装订线 / 录屏环+红点+外弧 /
// 验证器盾+钥匙孔；搜索/计算沿气泡簇同族线形。
void DrawToolIcon(Gdiplus::Graphics& g, const std::wstring& tool_id, float x,
                  float y, float k, Gdiplus::Color color) {
  Gdiplus::Pen pen(color, 1.35f * k);
  pen.SetStartCap(Gdiplus::LineCapRound);
  pen.SetEndCap(Gdiplus::LineCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush fill(color);
  auto rr = [&](float rx, float ry, float rw, float rh, float rad) {
    Gdiplus::GraphicsPath path;
    AddRoundRectPath(&path, x + rx * k, y + ry * k, rw * k, rh * k, rad * k);
    g.DrawPath(&pen, &path);
  };
  auto line = [&](float x0, float y0, float x1, float y1) {
    g.DrawLine(&pen, x + x0 * k, y + y0 * k, x + x1 * k, y + y1 * k);
  };
  if (tool_id == L"note") {
    rr(2.f, 0.5f, 8.f, 11.f, 1.5f);
    line(4.2f, 0.5f, 4.2f, 11.5f);
    line(6.f, 4.f, 8.6f, 4.f);
    line(6.f, 7.f, 8.6f, 7.f);
    line(6.f, 10.f, 7.6f, 10.f);
  } else if (tool_id == L"record") {
    g.DrawEllipse(&pen, x + 1.2f * k, y + 1.2f * k, 9.6f * k, 9.6f * k);
    Gdiplus::SolidBrush rec(Gdiplus::Color(255, 234, 84, 84));
    g.FillEllipse(&rec, x + 4.2f * k, y + 4.2f * k, 3.6f * k, 3.6f * k);
    Gdiplus::Pen arc(color, 1.1f * k);
    arc.SetStartCap(Gdiplus::LineCapRound);
    arc.SetEndCap(Gdiplus::LineCapRound);
    g.DrawArc(&arc, x - 0.6f * k, y - 0.6f * k, 13.2f * k, 13.2f * k, -55.f,
              90.f);
  } else if (tool_id == L"ssh") {
    rr(0.5f, 1.f, 11.f, 10.f, 1.8f);
    const Gdiplus::PointF prompt[3] = {{x + 3.f * k, y + 4.2f * k},
                                       {x + 5.6f * k, y + 6.2f * k},
                                       {x + 3.f * k, y + 8.2f * k}};
    g.DrawLines(&pen, prompt, 3);
    line(6.8f, 8.6f, 9.4f, 8.6f);
  } else if (tool_id == L"totp") {
    const Gdiplus::PointF shield[6] = {
        {x + 6.f * k, y + 0.5f * k},  {x + 10.5f * k, y + 2.2f * k},
        {x + 10.5f * k, y + 6.5f * k}, {x + 6.f * k, y + 11.5f * k},
        {x + 1.5f * k, y + 6.5f * k},  {x + 1.5f * k, y + 2.2f * k}};
    g.DrawPolygon(&pen, shield, 6);
    g.FillEllipse(&fill, x + 4.7f * k, y + 3.6f * k, 2.6f * k, 2.6f * k);
    line(6.f, 5.8f, 6.f, 8.6f);
  } else if (tool_id == L"search") {
    g.DrawEllipse(&pen, x + 1.f * k, y + 1.f * k, 8.f * k, 8.f * k);
    line(8.f, 8.f, 11.f, 11.f);
  } else if (tool_id == L"calculator") {
    rr(2.f, 0.5f, 8.f, 11.f, 1.5f);
    line(4.f, 3.5f, 8.f, 3.5f);
    for (int r = 0; r < 2; ++r) {
      for (int c = 0; c < 2; ++c) {
        g.FillEllipse(&fill, x + (3.8f + c * 3.4f) * k,
                      y + (5.8f + r * 3.2f) * k, 1.6f * k, 1.6f * k);
      }
    }
  } else {
    g.FillEllipse(&fill, x + 4.f * k, y + 4.f * k, 4.f * k, 4.f * k);
  }
}

}  // namespace

int DynamicIsland::S(int px) const {
  return MulDiv(px, dpi_ > 0 ? dpi_ : 96, 96);
}

int DynamicIsland::ComputeFullHeight() const {
  const int pages = (std::max)(1, static_cast<int>(page_names_.size()));
  const int pages_h = pages * S(kRowH) + (pages - 1) * S(kRowGap);
  const int folders = static_cast<int>(folders_.size());
  const int folders_h =
      folders > 0 ? (folders * S(kRowH) + (folders - 1) * S(kRowGap)) : 0;
  const int folder_sep = folders > 0 ? S(kSepGap) : 0;
  const int tool_rows = (static_cast<int>(tools_.size()) + 1) / 2;
  const int tools_h =
      tool_rows > 0 ? (tool_rows * S(kRowH) + (tool_rows - 1) * S(kRowGap)) : 0;
  const int tool_sep = tool_rows > 0 ? S(kSepGap) : 0;
  const int desired = S(kPadY) * 2 + S(kHeaderH) + pages_h + folder_sep +
                      folders_h + tool_sep + tools_h;
  const RECT work = PrimaryWorkArea();
  const int max_h = (std::max)(
      S(120),
      static_cast<int>(work.bottom - work.top) - S(kShadowT + kShadowB));
  return (std::min)(desired, max_h);
}

bool DynamicIsland::Create(HINSTANCE instance) {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DynamicIsland::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kIslandClass;
    RegisterClassExW(&wc);
    registered = true;
  }
  const RECT work = PrimaryWorkArea();
  dpi_ = (std::max)(96, DpiAtPoint({work.right - 20, (work.top + work.bottom) / 2}));
  const int vw = S(kPeekW);
  const int vh = ComputeFullHeight();
  const int w = vw + S(kShadowL + kShadowR);
  const int h = vh + S(kShadowT + kShadowB);
  const int x = (std::max)(static_cast<int>(work.left),
                           static_cast<int>(work.right) - S(kEdgeMargin) - vw -
                               S(kShadowL));
  const int min_vy = static_cast<int>(work.top) + S(kShadowT);
  const int max_vy =
      (std::max)(min_vy, static_cast<int>(work.bottom) - vh - S(kShadowB));
  int vy = anchor_y_ >= 0 ? anchor_y_
                          : (work.top + ((work.bottom - work.top) - vh) / 2);
  vy = (std::max)(min_vy, (std::min)(vy, max_vy));
  const int y = vy - S(kShadowT);

  hwnd_ = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kIslandClass,
      L"DeskTidyIsland", WS_POPUP, x, y, w, h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return false;
  }
  SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
  return true;
}

void DynamicIsland::Destroy() {
  if (hwnd_) {
    KillTimer(hwnd_, kTimerIslandAnim);
    KillTimer(hwnd_, kTimerIslandClock);
    KillTimer(hwnd_, kTimerIslandCollapse);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  ReleaseLayerBuffer();
  ReleaseFonts();
}

void DynamicIsland::ReleaseFonts() {
  delete font_time_;
  delete font_date_;
  delete font_page_;
  delete font_seal_;
  font_time_ = nullptr;
  font_date_ = nullptr;
  font_page_ = nullptr;
  font_seal_ = nullptr;
  delete font_family_;
  font_family_ = nullptr;
  delete fmt_center_;
  delete fmt_left_;
  fmt_center_ = nullptr;
  fmt_left_ = nullptr;
  font_dpi_ = 0;
}

void DynamicIsland::EnsureFonts() {
  const int dpi = dpi_ > 0 ? dpi_ : 96;
  if (font_time_ && font_dpi_ == dpi) {
    return;
  }
  ReleaseFonts();
  EnsureGdiplusIsland();
  font_family_ = new Gdiplus::FontFamily(L"Microsoft YaHei UI");
  if (!font_family_->IsAvailable()) {
    delete font_family_;
    font_family_ = nullptr;
  }
  const Gdiplus::FontFamily* face =
      font_family_ ? font_family_ : Gdiplus::FontFamily::GenericSansSerif();
  auto mk = [face, dpi](int base, Gdiplus::FontStyle style) {
    return new Gdiplus::Font(face,
                             static_cast<Gdiplus::REAL>(MulDiv(base, dpi, 96)),
                             style, Gdiplus::UnitPixel);
  };
  font_time_ = mk(16, Gdiplus::FontStyleBold);
  font_date_ = mk(10, Gdiplus::FontStyleRegular);
  font_page_ = mk(11, Gdiplus::FontStyleBold);
  font_seal_ = mk(10, Gdiplus::FontStyleBold);
  fmt_center_ = new Gdiplus::StringFormat();
  fmt_center_->SetAlignment(Gdiplus::StringAlignmentCenter);
  fmt_center_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  fmt_center_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  fmt_center_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  fmt_left_ = new Gdiplus::StringFormat();
  fmt_left_->SetAlignment(Gdiplus::StringAlignmentNear);
  fmt_left_->SetLineAlignment(Gdiplus::StringAlignmentCenter);
  fmt_left_->SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  fmt_left_->SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  font_dpi_ = dpi;
}

void DynamicIsland::SetPages(const std::vector<std::wstring>& page_names,
                             int current_page) {
  if (page_names.empty()) {
    page_names_ = {L"工作", L"文档"};
  } else {
    page_names_ = page_names;
  }
  current_page_ = (std::max)(
      0, (std::min)(current_page, static_cast<int>(page_names_.size()) - 1));
  if (hwnd_) {
    UpdateGeometry();
    if (IsWindowVisible(hwnd_)) {
      Present();
    }
  }
}

void DynamicIsland::SetFolders(std::vector<FolderEntry> folders) {
  std::vector<FolderEntry> clean;
  clean.reserve(folders.size());
  for (auto& f : folders) {
    if (f.path.empty()) continue;
    if (f.name.empty()) f.name = L"文件夹";
    clean.push_back(std::move(f));
  }
  bool same = (clean.size() == folders_.size());
  if (same) {
    for (size_t i = 0; i < clean.size(); ++i) {
      if (clean[i].name != folders_[i].name ||
          clean[i].path != folders_[i].path) {
        same = false;
        break;
      }
    }
  }
  if (same) return;
  folders_ = std::move(clean);
  hover_slot_ = -1;
  if (hwnd_) {
    UpdateGeometry();
    if (IsWindowVisible(hwnd_)) {
      Present();
    }
  }
}

void DynamicIsland::SetTools(std::vector<ToolEntry> tools) {
  bool same = (tools.size() == tools_.size());
  if (same) {
    for (size_t i = 0; i < tools.size(); ++i) {
      if (tools[i].id != tools_[i].id || tools[i].label != tools_[i].label) {
        same = false;
        break;
      }
    }
  }
  if (same) return;
  tools_ = std::move(tools);
  hover_slot_ = -1;
  if (hwnd_) {
    UpdateGeometry();
    if (IsWindowVisible(hwnd_)) {
      Present();
    }
  }
}

void DynamicIsland::SetCurrentPage(int current_page) {
  const int clamped = (std::max)(
      0, (std::min)(current_page,
                    (std::max)(0, static_cast<int>(page_names_.size()) - 1)));
  if (current_page_ == clamped) return;
  current_page_ = clamped;
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void DynamicIsland::SetFenceStyle(const FenceStylePreset* preset) {
  preset_ = preset;
  const uint32_t fp =
      preset ? theme_surface::Fingerprint(*preset) : 0;
  if (fp == preset_fp_) {
    return;
  }
  preset_fp_ = fp;
  // 不做同指针早退（变色龙原地刷新指针不变）：指纹守卫在上方，
  // 色值变了指纹必变。隐藏时不画，SetVisible 显示时 Present()
  // 读的是最新 preset_，不会是旧色。
  if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

void DynamicIsland::SetAnchorY(int y) {
  anchor_y_ = y;
  if (hwnd_) {
    UpdateGeometry();
  }
}

void DynamicIsland::Show() { SetVisible(true); }
void DynamicIsland::Hide() { SetVisible(false); }

void DynamicIsland::SetVisible(bool on) {
  want_visible_ = on;
  if (!hwnd_) return;
  if (!want_visible_) {
    dragging_ = false;
    drag_moved_ = false;
    hover_slot_ = -1;
    keyboard_pinned_ = false;
    keyboard_slot_ = -1;
    if (GetCapture() == hwnd_) {
      ReleaseCapture();
    }
    KillTimer(hwnd_, kTimerIslandAnim);
    KillTimer(hwnd_, kTimerIslandClock);
    KillTimer(hwnd_, kTimerIslandCollapse);
    expand_t_ = 0.f;
    expand_target_ = 0.f;
    ShowWindow(hwnd_, SW_HIDE);
    return;
  }
  UpdateGeometry();
  if (!IsWindowVisible(hwnd_)) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  }
  AttachToDesktopLayer();
  SetTimer(hwnd_, kTimerIslandClock, 15000, nullptr);
  Present();
}

void DynamicIsland::AttachToDesktopLayer() {
  if (!hwnd_) return;
  if (!AttachOverlayToDesktop(hwnd_, want_visible_)) {
    ForceAttachOverlayToDesktop(hwnd_, want_visible_);
  }
  if (want_visible_) {
    RaiseOverlayInDesktopBand(hwnd_);
  }
}

void DynamicIsland::RefreshLayer() {
  if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
    Present();
  }
}

void DynamicIsland::UpdateGeometry() {
  if (!hwnd_) return;
  const RECT work = PrimaryWorkArea();
  dpi_ = (std::max)(96, DpiAtPoint({work.right - 20, (work.top + work.bottom) / 2}));
  const int peek_w = S(kPeekW);
  const int full_w = S(kExpandW);
  const float e = 1.f - std::pow(1.f - expand_t_, 3.f);
  const int vw = peek_w + static_cast<int>((full_w - peek_w) * e + 0.5f);
  const int vh = ComputeFullHeight();
  const int w = vw + S(kShadowL + kShadowR);
  const int h = vh + S(kShadowT + kShadowB);
  // 窗体物理边界严格受限于 WorkArea（含阴影边距），绝不侵入任务栏。
  const int x = (std::max)(static_cast<int>(work.left),
                           static_cast<int>(work.right) - S(kEdgeMargin) - vw -
                               S(kShadowL));
  const int min_y = static_cast<int>(work.top) + S(kShadowT);
  const int max_y =
      (std::max)(min_y, static_cast<int>(work.bottom) - vh - S(kShadowB));
  int vy = anchor_y_ >= 0 ? anchor_y_
                          : (work.top + ((work.bottom - work.top) - vh) / 2);
  vy = (std::max)(min_y, (std::min)(vy, max_y));
  SetOverlayScreenPos(hwnd_, x, vy - S(kShadowT), w, h, SWP_NOZORDER);
  RebuildSlots(vw, vh);
}

void DynamicIsland::RebuildSlots(int w, int h) {
  slots_.clear();
  const int pad_x = S(kPadX);
  const int pages = (std::max)(1, static_cast<int>(page_names_.size()));
  const int folders = static_cast<int>(folders_.size());
  const int tool_rows = (static_cast<int>(tools_.size()) + 1) / 2;
  const int folder_sep = folders > 0 ? S(kSepGap) : 0;
  const int tool_sep = tool_rows > 0 ? S(kSepGap) : 0;
  const int avail =
      (std::max)(S(60), h - S(kPadY) * 2 - S(kHeaderH) - folder_sep - tool_sep);
  const int total_rows = pages + folders + tool_rows;
  int gap = S(kRowGap);
  int row_h = S(kRowH);
  if (total_rows * row_h + (std::max)(0, total_rows - 1) * gap > avail) {
    gap = (std::max)(2, S(2));
    row_h = (std::max)(S(18),
                       (avail - (std::max)(0, total_rows - 1) * gap) /
                           (std::max)(1, total_rows));
  }
  int y = S(kPadY) + S(kHeaderH);
  const int full_inner_w = (std::max)(1, w - pad_x * 2);
  const int ox = S(kShadowL);  // 槽位存窗体客户区坐标（视觉坐标+投影边距）
  const int oy = S(kShadowT);

  for (int i = 0; i < static_cast<int>(page_names_.size()); ++i) {
    HitSlot hs;
    hs.kind = SlotKind::Page;
    hs.index = i;
    hs.rc = {ox + pad_x, oy + y, ox + pad_x + full_inner_w, oy + y + row_h};
    slots_.push_back(hs);
    y += row_h + gap;
  }
  if (folders > 0) {
    y += folder_sep - gap;
    for (int f = 0; f < folders; ++f) {
      HitSlot hs;
      hs.kind = SlotKind::Folder;
      hs.index = f;
      hs.rc = {ox + pad_x, oy + y, ox + pad_x + full_inner_w, oy + y + row_h};
      slots_.push_back(hs);
      y += row_h + gap;
    }
  }
  if (tool_rows > 0) {
    y += tool_sep - gap;
    const int col_gap = S(6);
    const int col_w = (std::max)(1, (full_inner_w - col_gap) / 2);
    const int n_tools = static_cast<int>(tools_.size());
    for (int t = 0; t < n_tools; ++t) {
      const int row = t / 2;
      const int col = t % 2;
      const bool solo_last = (t == n_tools - 1) && (col == 0);
      HitSlot hs;
      hs.kind = SlotKind::Tool;
      hs.index = t;
      const int bx = pad_x + col * (col_w + col_gap);
      const int by = y + row * (row_h + gap);
      const int bw = solo_last ? full_inner_w : col_w;
      hs.rc = {ox + bx, oy + by, ox + bx + bw, oy + by + row_h};
      slots_.push_back(hs);
    }
  }
}

void DynamicIsland::KickAnim(float target) {
  expand_target_ = (std::max)(0.f, (std::min)(1.f, target));
  if (!hwnd_) return;
  if (expand_target_ > 0.5f) {
    KillTimer(hwnd_, kTimerIslandCollapse);
  } else if (keyboard_pinned_) {
    // Keyboard-pinned open: hover-leave / collapse-timer paths must not
    // fold the island under the keyboard cursor. EndKeyboardMode clears
    // the pin first, then collapses through here.
    return;
  }
  if (IsBalancedGameModeSuspended() || SystemReducedMotion()) {
    expand_t_ = expand_target_;
    KillTimer(hwnd_, kTimerIslandAnim);
    UpdateGeometry();
    Present();
    return;
  }
  SetTimer(hwnd_, kTimerIslandAnim, 16, nullptr);
  TickAnim();
}

void DynamicIsland::TickAnim() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    if (hwnd_) KillTimer(hwnd_, kTimerIslandAnim);
    return;
  }
  const float d = expand_target_ - expand_t_;
  if (std::fabs(d) < 0.015f) {
    expand_t_ = expand_target_;
    KillTimer(hwnd_, kTimerIslandAnim);
  } else {
    expand_t_ += d * 0.28f;
  }
  UpdateGeometry();
  Present();
}

void DynamicIsland::ActivateSlot(int slot) {
  if (slot < 0 || slot >= static_cast<int>(slots_.size())) {
    return;
  }
  const HitSlot hs = slots_[static_cast<size_t>(slot)];
  if (hs.kind == SlotKind::Page) {
    if (on_select_page_) on_select_page_(hs.index);
  } else if (hs.kind == SlotKind::Folder) {
    if (hs.index >= 0 && hs.index < static_cast<int>(folders_.size()) &&
        on_folder_) {
      on_folder_(folders_[static_cast<size_t>(hs.index)].path);
    }
  } else if (hs.index >= 0 && hs.index < static_cast<int>(tools_.size()) &&
             on_tool_) {
    on_tool_(tools_[static_cast<size_t>(hs.index)].id);
  }
}

void DynamicIsland::EndKeyboardMode(bool collapse) {
  keyboard_pinned_ = false;
  keyboard_slot_ = -1;
  if (collapse) {
    KickAnim(0.f);
  } else if (hwnd_ && IsWindowVisible(hwnd_)) {
    Present();
  }
}

bool DynamicIsland::ToggleKeyboardExpand() {
  if (keyboard_pinned_) {
    EndKeyboardMode(true);
    return true;
  }
  if (!hwnd_ || !want_visible_ || !IsWindowVisible(hwnd_)) {
    return false;
  }
  keyboard_pinned_ = true;
  UpdateGeometry();  // slots_ at the expanded width before picking one
  keyboard_slot_ = slots_.empty() ? -1 : 0;
  for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
    const HitSlot& hs = slots_[static_cast<size_t>(i)];
    if (hs.kind == SlotKind::Page && hs.index == current_page_) {
      keyboard_slot_ = i;
      break;
    }
  }
  KickAnim(1.f);
  Present();
  return true;
}

void DynamicIsland::HandleKeyboardKey(UINT vk, bool shift) {
  if (!keyboard_pinned_) {
    return;
  }
  const int n = static_cast<int>(slots_.size());
  if (vk == VK_ESCAPE) {
    EndKeyboardMode(true);
    return;
  }
  if (n == 0) {
    return;
  }
  if (keyboard_slot_ < 0 || keyboard_slot_ >= n) {
    keyboard_slot_ = 0;
  }
  if (vk == VK_RETURN || vk == VK_SPACE) {
    const int slot = keyboard_slot_;
    EndKeyboardMode(true);
    ActivateSlot(slot);
    return;
  }
  int next = keyboard_slot_;
  if (vk == VK_DOWN || vk == VK_RIGHT || (vk == VK_TAB && !shift)) {
    next = (keyboard_slot_ + 1) % n;
  } else if (vk == VK_UP || vk == VK_LEFT || (vk == VK_TAB && shift)) {
    next = (keyboard_slot_ + n - 1) % n;
  } else if (vk == VK_HOME) {
    next = 0;
  } else if (vk == VK_END) {
    next = n - 1;
  } else {
    return;
  }
  keyboard_slot_ = next;
  Present();
}

RECT DynamicIsland::VisualRect() const {
  RECT rc{};
  if (hwnd_) GetWindowRect(hwnd_, &rc);
  rc.left += S(kShadowL);
  rc.top += S(kShadowT);
  rc.right -= S(kShadowR);
  rc.bottom -= S(kShadowB);
  return rc;
}

int DynamicIsland::HitTestSlot(int x, int y) const {
  if (expand_t_ < 0.55f) {
    return -1;
  }
  for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
    const RECT& r = slots_[static_cast<size_t>(i)].rc;
    if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
      return i;
    }
  }
  return -1;
}

LRESULT CALLBACK DynamicIsland::WndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                        LPARAM lparam) {
  DynamicIsland* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<DynamicIsland*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<DynamicIsland*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_NCDESTROY) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    self->hwnd_ = nullptr;
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  return self->HandleMessage(msg, wparam, lparam);
}

LRESULT DynamicIsland::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_APP + 62) {
    // Keyboard-mode key posted by the App LL hook (vk + shift flag).
    HandleKeyboardKey(static_cast<UINT>(wparam), lparam != 0);
    return 0;
  }
  if (msg == WM_SYSCOMMAND && FilterDesktopChromeSysCommand(wparam)) {
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    FilterDesktopChromeWindowPosChanging(reinterpret_cast<WINDOWPOS*>(lparam));
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    const RECT work = PrimaryWorkArea();
    if (!PtInRect(&work, pt)) {
      return HTTRANSPARENT;
    }
    // 投影边距区穿透：不吃桌面点击、不触发展开悬停。
    const RECT visual = VisualRect();
    if (!PtInRect(&visual, pt)) {
      return HTTRANSPARENT;
    }
    return HTCLIENT;
  }
  switch (msg) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_TIMER:
      if (wparam == kTimerIslandAnim) {
        TickAnim();
        return 0;
      }
      if (wparam == kTimerIslandClock) {
        if (expand_t_ >= 0.45f && !IsBalancedGameModeSuspended() &&
            IsWindowVisible(hwnd_)) {
          Present();
        }
        return 0;
      }
      if (wparam == kTimerIslandCollapse) {
        KillTimer(hwnd_, kTimerIslandCollapse);
        if (!dragging_) {
          hover_slot_ = -1;
          KickAnim(0.f);
        }
        return 0;
      }
      break;
    case WM_LBUTTONDOWN: {
      POINT pt{};
      GetCursorPos(&pt);
      RECT rc{};
      GetWindowRect(hwnd_, &rc);
      pressed_collapsed_ = (expand_t_ < 0.55f);
      pressed_slot_ = pressed_collapsed_
                          ? -1
                          : HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      dragging_ = true;
      drag_moved_ = false;
      drag_start_y_ = pt.y;
      drag_origin_top_ = rc.top + S(kShadowT);  // 视觉岛体顶边
      KillTimer(hwnd_, kTimerIslandCollapse);
      if (expand_target_ < 0.99f) {
        KickAnim(1.f);
      }
      SetCapture(hwnd_);
      if (pressed_slot_ >= 0) {
        // 按压视觉依赖 hover 同槽（拖出即撤销）；光标静止、岛在
        // 其下展开时 hover 可能尚未落槽，按下时补齐并立即重绘。
        hover_slot_ = pressed_slot_;
        Present();
      }
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (dragging_ && (wparam & MK_LBUTTON)) {
        POINT pt{};
        GetCursorPos(&pt);
        if (std::abs(pt.y - drag_start_y_) >= S(5)) {
          if (!drag_moved_ && pressed_slot_ >= 0) {
            // 进入拖岛：撤销槽位按压视觉（此后是移动岛体，不是按键）。
            pressed_slot_ = -1;
            Present();
          }
          drag_moved_ = true;
        }
        if (drag_moved_) {
          const RECT work = PrimaryWorkArea();
          const int h = ComputeFullHeight();
          int ny = drag_origin_top_ + (pt.y - drag_start_y_);
          ny = (std::max)(static_cast<int>(work.top) + S(8),
                          (std::min)(ny, static_cast<int>(work.bottom) - h - S(8)));
          anchor_y_ = ny;
          UpdateGeometry();
        }
        return 0;
      }
      // Mouse takes over from keyboard mode: drop the pin/cursor so
      // hover owns the island again (collapse-on-leave resumes).
      if (keyboard_pinned_) {
        keyboard_pinned_ = false;
        keyboard_slot_ = -1;
      }
      TRACKMOUSEEVENT tme{};
      tme.cbSize = sizeof(tme);
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = hwnd_;
      TrackMouseEvent(&tme);
      KillTimer(hwnd_, kTimerIslandCollapse);
      if (expand_target_ < 0.99f) {
        KickAnim(1.f);
      }
      const int hit = HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      if (hit != hover_slot_) {
        hover_slot_ = hit;
        Present();
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      if (!dragging_) {
        hover_slot_ = -1;
        Present();
        SetTimer(hwnd_, kTimerIslandCollapse, 260, nullptr);
      }
      return 0;
    case WM_LBUTTONUP: {
      const bool moved = drag_moved_;
      const bool was_collapsed = pressed_collapsed_;
      const int orig_slot = pressed_slot_;
      dragging_ = false;
      drag_moved_ = false;
      pressed_collapsed_ = false;
      pressed_slot_ = -1;
      if (GetCapture() == hwnd_) {
        ReleaseCapture();
      }
      auto finish_hover_check = [&]() {
        if (!hwnd_ || !IsWindow(hwnd_)) return;
        POINT cur{};
        const RECT wrc = VisualRect();
        if (GetCursorPos(&cur) && !PtInRect(&wrc, cur)) {
          hover_slot_ = -1;
          KickAnim(0.f);
        } else {
          TRACKMOUSEEVENT tme{};
          tme.cbSize = sizeof(tme);
          tme.dwFlags = TME_LEAVE;
          tme.hwndTrack = hwnd_;
          TrackMouseEvent(&tme);
        }
      };
      if (moved) {
        AttachToDesktopLayer();
        if (on_anchor_changed_) {
          on_anchor_changed_(anchor_y_);
        }
        finish_hover_check();
        return 0;
      }
      if (orig_slot >= 0 && !moved) {
        Present();  // 清除按压视觉，再执行槽位动作
      }
      // 收起态点击仅触发展开，不误触下方分页或工具按钮；展开态需按下/抬起在同一槽位。
      if (!was_collapsed) {
        const int hit = HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        if (hit >= 0 && hit == orig_slot && hit < static_cast<int>(slots_.size())) {
          const HitSlot& hs = slots_[static_cast<size_t>(hit)];
          if (hs.kind == SlotKind::Page) {
            if (on_select_page_) on_select_page_(hs.index);
          } else if (hs.kind == SlotKind::Folder) {
            if (hs.index >= 0 && hs.index < static_cast<int>(folders_.size()) &&
                on_folder_) {
              on_folder_(folders_[static_cast<size_t>(hs.index)].path);
            }
          } else if (hs.index >= 0 &&
                     hs.index < static_cast<int>(tools_.size()) && on_tool_) {
            on_tool_(tools_[static_cast<size_t>(hs.index)].id);
          }
        }
      }
      finish_hover_check();
      return 0;
    }
    case WM_CAPTURECHANGED:
      if (dragging_) {
        dragging_ = false;
        drag_moved_ = false;
        pressed_slot_ = -1;
        pressed_collapsed_ = false;
        AttachToDesktopLayer();
        POINT cur{};
        const RECT wrc = VisualRect();
        if (GetCursorPos(&cur) && !PtInRect(&wrc, cur)) {
          hover_slot_ = -1;
          KickAnim(0.f);
        }
      }
      return 0;
    case WM_RBUTTONUP: {
      POINT pt{};
      GetCursorPos(&pt);
      const int hit = HitTestSlot(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      std::wstring folder_path;
      if (hit >= 0 && hit < static_cast<int>(slots_.size()) &&
          slots_[static_cast<size_t>(hit)].kind == SlotKind::Folder) {
        const int idx = slots_[static_cast<size_t>(hit)].index;
        if (idx >= 0 && idx < static_cast<int>(folders_.size())) {
          folder_path = folders_[static_cast<size_t>(idx)].path;
        }
      }
      HMENU menu = CreatePopupMenu();
      if (!folder_path.empty()) {
        AppendMenuW(menu, MF_STRING, 2, Tr("island_open_folder").c_str());
        AppendMenuW(menu, MF_STRING, 3, Tr("island_reveal_explorer").c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
      }
      AppendMenuW(menu, MF_STRING, 1, Tr("island_hide").c_str());
      int cmd = 0;
      {
        ScopedDesktopPopupMenuGuard menu_guard(hwnd_);
        cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                             pt.x, pt.y, 0, hwnd_, nullptr);
      }
      DestroyMenu(menu);
      PostMessageW(hwnd_, WM_NULL, 0, 0);
      if (cmd == 1) {
        Hide();
        if (on_hide_) on_hide_();
      } else if (cmd == 2 && !folder_path.empty()) {
        if (on_folder_) on_folder_(folder_path);
      } else if (cmd == 3 && !folder_path.empty()) {
        const std::wstring args = L"/select,\"" + folder_path + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr,
                      SW_SHOWNORMAL);
      } else if (hwnd_ && IsWindow(hwnd_)) {
        POINT cur{};
        const RECT wrc = VisualRect();
        if (GetCursorPos(&cur) && !PtInRect(&wrc, cur)) {
          hover_slot_ = -1;
          KickAnim(0.f);
        }
      }
      return 0;
    }
    case WM_DPICHANGED:
      InvalidateDisplayGeomCache();
      dpi_ = HIWORD(wparam) > 0 ? HIWORD(wparam) : 96;
      UpdateGeometry();
      Present();
      return 0;
    case WM_DESTROY:
      KillTimer(hwnd_, kTimerIslandAnim);
      KillTimer(hwnd_, kTimerIslandClock);
      KillTimer(hwnd_, kTimerIslandCollapse);
      ReleaseLayerBuffer();
      ReleaseFonts();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void DynamicIsland::Present() {
  if (!hwnd_ || !IsWindowVisible(hwnd_)) {
    return;
  }
  RECT wr{};
  GetWindowRect(hwnd_, &wr);
  const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
  const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
  // 视觉岛体尺寸（窗体含投影边距）；几何/槽位/展开动画口径不变。
  const int vw = (std::max)(1, w - S(kShadowL + kShadowR));
  const int vh = (std::max)(1, h - S(kShadowT + kShadowB));
  RebuildSlots(vw, vh);
  EnsureGdiplusIsland();
  EnsureFonts();
  if (!EnsureLayerBuffer(w, h)) {
    return;
  }
  std::memset(layer_bits_, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

  {
    Gdiplus::Graphics g(layer_dc_);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetTextContrast(4);
    g.TranslateTransform(static_cast<float>(S(kShadowL)),
                         static_cast<float>(S(kShadowT)));

    const float u = (dpi_ > 0 ? dpi_ : 96) / 96.f;  // 笔宽/内缩 DPI 系数
    const float fw = static_cast<float>(vw) - 1.5f;
    const float fh = static_cast<float>(vh) - 1.5f;

    // ---- Palette derived from the fence preset (theme_surface 同源派生) ----
    // 底 = 三停靠渐变抬到 island_alpha（下止点 −14）；字 = title，次级字
    // 弱化 20%（theme_surface 口径）；边 = edge_color；光影 = sheen_color 按类型落位（A 版
    // 强度 ×1.25）+ 顶部镜面高光；圆角 = 预设 radius 向 A 版 20 收拢
    // （clamp 16–22，保留各主题形态差异），收起胶囊恒半宽、展开过程
    // 平滑过渡。投影色/峰值派生自预设 shadow。
    const FenceStylePreset& st =
        preset_ ? *preset_ : DefaultFenceStyle();
    const theme_surface::Palette pal = theme_surface::Derive(st);
    const bool light = st.light;
    const float ease = 1.f - std::pow(1.f - expand_t_, 3.f);
    const float rad_full = static_cast<float>(
        S((std::max)(16, (std::min)(22, static_cast<int>(st.radius)))));
    const float rad = (std::min)(
        fw * 0.5f,
        static_cast<float>(S(kPeekW)) * 0.5f +
            (rad_full - static_cast<float>(S(kPeekW)) * 0.5f) * ease);

    Gdiplus::GraphicsPath card;
    AddRoundRectPath(&card, 0.5f, 0.5f, fw, fh, rad);

    // 柔和投影（岛窗外扩边距承载，向左下偏移不裁边）。
    {
      const int peak = (std::max)(
          48, (std::min)(120, static_cast<int>(
                                  theme_surface::AlphaOf(pal.shadow) * 1.15f +
                                  0.5f)));
      SoftShadow(g, 0.5f, 0.5f, fw, fh, rad,
                 ArgbColor(theme_surface::WithAlpha(pal.shadow, 255)), peak,
                 10.f * u, 7.f * u, -4.f * u);
    }

    {
      Gdiplus::LinearGradientBrush fill(
          Gdiplus::PointF(0.f, 0.f), Gdiplus::PointF(0.f, fh),
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.island_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.island_alpha))));
      Gdiplus::Color stops[3] = {
          CrColor(pal.bg_top,
                  static_cast<BYTE>(pal.AlphaTop(pal.island_alpha))),
          CrColor(pal.bg_mid,
                  static_cast<BYTE>(pal.AlphaMid(pal.island_alpha))),
          CrColor(pal.bg_bottom,
                  static_cast<BYTE>(pal.AlphaBottom(pal.island_alpha)))};
      Gdiplus::REAL pos[3] = {0.f, pal.mid_pos, 1.f};
      fill.SetInterpolationColors(stops, pos, 3);
      g.FillPath(&fill, &card);
    }

    const Gdiplus::GraphicsState st_clip = g.Save();
    g.SetClip(&card, Gdiplus::CombineModeIntersect);
    {
      // sheen 材质光：色取 sheen_color，alpha ×1.25（A 版加强），落位
      // 按类型（刃光斜带 / 底辉光 / 其余顶部漫射），与分区同语言。
      Gdiplus::Color sc = ArgbColor(st.sheen_color);
      sc = Gdiplus::Color(
          static_cast<BYTE>((std::min)(255, static_cast<int>(sc.GetA() * 1.25f))),
          sc.GetR(), sc.GetG(), sc.GetB());
      const Gdiplus::Color sc0(0, sc.GetR(), sc.GetG(), sc.GetB());
      if (st.sheen == FenceSheen::kBlade) {
        Gdiplus::LinearGradientBrush blade(
            Gdiplus::PointF(0.f, 0.f),
            Gdiplus::PointF((std::max)(fw * 0.9f, static_cast<float>(S(90))),
                            fh * 0.55f),
            sc0, sc0);
        Gdiplus::Color cols[4] = {sc0, sc,
                                  Gdiplus::Color(
                                      static_cast<BYTE>(sc.GetA() / 3),
                                      sc.GetR(), sc.GetG(), sc.GetB()),
                                  sc0};
        Gdiplus::REAL pos[4] = {0.f, 0.32f, 0.45f, 0.75f};
        blade.SetInterpolationColors(cols, pos, 4);
        g.FillRectangle(&blade, 0.f, 0.f, fw + 1.f, fh + 1.f);
      } else if (st.sheen == FenceSheen::kBottomGlow) {
        const float glow_h = fh * 0.45f;
        Gdiplus::LinearGradientBrush glow(
            Gdiplus::PointF(0.f, fh - glow_h), Gdiplus::PointF(0.f, fh), sc0,
            sc);
        g.FillRectangle(&glow, 0.f, fh - glow_h, fw + 1.f, glow_h + 1.f);
      } else if (st.sheen != FenceSheen::kNone) {
        Gdiplus::LinearGradientBrush wash(
            Gdiplus::PointF(0.f, 0.f),
            Gdiplus::PointF(fw * 0.35f, fh * 0.38f), sc, sc0);
        g.FillRectangle(&wash, 0.f, 0.f, fw + 1.f, fh * 0.38f);
      }
      // 顶部镜面高光（A 版）：展开态纵深 30%，收起胶囊 22%。
      GlossTop(g, 0.5f, 0.5f, fw, fh, light ? 44 : 30,
               expand_t_ < 0.45f ? 0.22f : 0.30f);
    }

    Gdiplus::SolidBrush ink_main(CrColor(pal.ink, 255));
    // Date line only: pal.muted is calibrated against bg_mid, but the
    // date sits in the header over the bg_top end of the gradient,
    // where sunset's warm top drops it to ~3.9-4.3:1. Blend 35%
    // toward ink locally (top stop >=4.56 all six) instead of
    // touching the shared muted definition.
    Gdiplus::SolidBrush ink_muted(CrColor(
        theme_surface::Blend(pal.muted, pal.ink, 0.35f), 255));
    // 强调色底（选中页胶囊）上的文字，按 button_fill 亮度选白/深墨。
    // 渐变以 button_fill 为基（云白 raw accent 白字仅 4.24:1），且
    // 浅色提亮收窄 0.28→0.08→0.04：0.08 时云白渐变顶端白字
    // 3.93:1、字形上缘（约 25% 高）4.25:1；0.04 时顶端 4.25:1、
    // 字形上缘 4.49:1、中心 4.76:1（青瓷/琉璃顶端 5.16/5.27）。
    // 顶端仍非文字带（字形不贴顶），且 +4% 白→−10% 黑的跨度加
    // 光泽层仍保留玻璃纵深；深色提亮 0.18 不动（深墨字在顶端
    // 最安全，7.15–8.00:1），压暗 0.10 保底端 ≥4.9:1。
    Gdiplus::SolidBrush on_accent_ink(CrColor(pal.on_accent, 255));
    const Gdiplus::Color acc_hi = BlendCr(
        pal.button_fill, RGB(255, 255, 255), light ? 0.04f : 0.18f, 255);
    const Gdiplus::Color acc_lo =
        BlendCr(pal.button_fill, RGB(0, 0, 0), 0.10f, 255);

    if (expand_t_ < 0.45f) {
      // 收起态（A 版）：顶部饰品微点 + 各页指示珠（当前页渐变拉长+
      // 光泽），投影/双层边缘光与展开态同语言。
      const float cx = fw * 0.5f + 0.5f;
      if (Gdiplus::Bitmap* orn =
              IslandOrnament(st.ornament_id, S(11))) {
        DrawOrnamentFit(g, orn, cx, static_cast<float>(S(12)) + S(11) * 0.5f,
                        static_cast<float>(S(11)));
      } else {
        Gdiplus::SolidBrush dot(CrColor(st.accent, 255));
        const float dr = static_cast<float>(S(2));
        g.FillEllipse(&dot, cx - dr, static_cast<float>(S(14)) - dr, dr * 2.f,
                      dr * 2.f);
      }
      const float dot_w = static_cast<float>(S(4)) + 0.5f * u;
      const int n = (std::max)(1, static_cast<int>(page_names_.size()));
      const float step_y = static_cast<float>(S(14)) + 0.5f * u;
      const float sel_h = static_cast<float>(S(20));
      const float total_h = (n - 1) * step_y + sel_h;
      float py = (fh - total_h) * 0.5f + static_cast<float>(S(11));
      py = (std::min)(py, fh - total_h - static_cast<float>(S(6)));
      for (int i = 0; i < n; ++i) {
        const bool on = (i == current_page_);
        const float dh = on ? sel_h : dot_w;
        Gdiplus::GraphicsPath dp;
        AddRoundRectPath(&dp, cx - dot_w * 0.5f, py, dot_w, dh, dot_w * 0.5f);
        if (on) {
          Gdiplus::LinearGradientBrush grad(
              Gdiplus::PointF(0.f, py), Gdiplus::PointF(0.f, py + dh), acc_hi,
              acc_lo);
          g.FillPath(&grad, &dp);
          const Gdiplus::GraphicsState gs = g.Save();
          g.SetClip(&dp, Gdiplus::CombineModeIntersect);
          GlossTop(g, cx - dot_w * 0.5f, py, dot_w, dh, 120, 0.5f);
          g.Restore(gs);
        } else {
          Gdiplus::SolidBrush dim(CrColor(st.title, light ? 110 : 130));
          g.FillPath(&dim, &dp);
        }
        py += dh + (step_y - dot_w);
      }
    } else {
      // 展开态（A 版）：饰品圆徽+时间左对齐头部 / 分页去框行 /
      // 渐隐分隔+中央母题 / 工具图标+文字。
      SYSTEMTIME lt{};
      GetLocalTime(&lt);
      wchar_t time_buf[16]{};
      swprintf_s(time_buf, L"%02u:%02u", lt.wHour, lt.wMinute);
      static constexpr const char* kWeekdayKeys[7] = {
          "weekday_sun", "weekday_mon", "weekday_tue", "weekday_wed",
          "weekday_thu", "weekday_fri", "weekday_sat"};
      wchar_t date_buf[32]{};
      swprintf_s(date_buf, L"%u/%u %s", lt.wMonth, lt.wDay,
                 Tr(kWeekdayKeys[lt.wDayOfWeek % 7]).c_str());

      const Gdiplus::Font& f_time = *font_time_;
      const Gdiplus::Font& f_date = *font_date_;
      const Gdiplus::Font& f_page = *font_page_;
      const Gdiplus::Font& f_tool = *font_seal_;
      const Gdiplus::StringFormat& fmt_c = *fmt_center_;
      const Gdiplus::StringFormat& fmt_l = *fmt_left_;

      const float pad_x = static_cast<float>(S(kPadX));
      const float pad_y = static_cast<float>(S(kPadY));
      {
        // 头部：饰品 PNG 入 plate 圆徽（缺失回退矢量母题徽记），
        // 时间/日期左对齐编辑式排版。
        const float badge = static_cast<float>(S(26));
        const float bx = pad_x;
        const float by = pad_y + 1.5f * u;
        Gdiplus::SolidBrush badge_fill(ArgbColor(theme_surface::WithAlpha(
            pal.plate, light ? 90 : 70)));
        g.FillEllipse(&badge_fill, bx, by, badge, badge);
        Gdiplus::Pen badge_rim(
            ArgbColor(theme_surface::WithAlpha(pal.plate_edge, 90)), 0.9f * u);
        g.DrawEllipse(&badge_rim, bx, by, badge, badge);
        const float bcx = bx + badge * 0.5f;
        const float bcy = by + badge * 0.5f;
        if (Gdiplus::Bitmap* orn =
                IslandOrnament(st.ornament_id, S(21))) {
          DrawOrnamentFit(g, orn, bcx, bcy, badge * 0.78f);
        } else {
          const float ms = static_cast<float>(S(14));
          const float mx = bcx - ms * 0.5f;
          const float my = bcy - ms * 0.5f;
          const Gdiplus::Color dc = ArgbColor(st.decor_color);
          if (st.title_dot == FenceTitleDot::kSeal) {
            // Seal carries the 瓷 glyph in on_accent ink: fill from
            // button_fill (the ink's paired surface), not raw accent.
            // Celadon is the only seal preset and its button_fill is
            // the raw accent, so this is consistency, not a recolour.
            Gdiplus::SolidBrush seal(CrColor(pal.button_fill, 255));
            Gdiplus::GraphicsPath sp;
            AddRoundRectPath(&sp, mx, my, ms, ms, 3.f * u);
            g.FillPath(&seal, &sp);
            g.DrawString(L"瓷", -1, font_seal_, Gdiplus::RectF(mx, my, ms, ms),
                         &fmt_c, &on_accent_ink);
          } else if (st.title_dot == FenceTitleDot::kRing) {
            Gdiplus::Pen ring(CrColor(st.accent, 220), 1.6f * u);
            g.DrawEllipse(&ring, mx + 1.f, my + 1.f, ms - 2.f, ms - 2.f);
            Gdiplus::SolidBrush dot(CrColor(st.accent, 255));
            const float dr = static_cast<float>(S(2));
            g.FillEllipse(&dot, bcx - dr, bcy - dr, dr * 2.f, dr * 2.f);
          } else if (st.decor == FenceDecor::kCornerTicks) {
            Gdiplus::Pen tick(dc, 2.f * u);
            tick.SetStartCap(Gdiplus::LineCapRound);
            tick.SetEndCap(Gdiplus::LineCapRound);
            g.DrawLine(&tick, mx, my, mx + ms, my);
            g.DrawLine(&tick, mx, my, mx, my + ms);
          } else if (st.decor == FenceDecor::kRivetsGoldLine) {
            Gdiplus::SolidBrush rivet(dc);
            g.FillEllipse(&rivet, mx + ms * 0.22f, my + ms * 0.22f,
                          ms * 0.56f, ms * 0.56f);
            Gdiplus::SolidBrush glint(Gdiplus::Color(255, 255, 240, 205));
            g.FillEllipse(&glint, mx + ms * 0.36f, my + ms * 0.30f,
                          ms * 0.20f, ms * 0.20f);
          } else if (st.decor == FenceDecor::kWave) {
            Gdiplus::Pen wave(dc, 1.8f * u);
            wave.SetStartCap(Gdiplus::LineCapRound);
            wave.SetEndCap(Gdiplus::LineCapRound);
            Gdiplus::PointF pts[9];
            for (int i = 0; i < 9; ++i) {
              pts[i] = Gdiplus::PointF(
                  mx + ms * i / 8.f,
                  bcy + static_cast<float>(S(2)) *
                            std::sin(i / 8.f * 6.28318f));
            }
            g.DrawLines(&wave, pts, 9);
          } else {
            Gdiplus::SolidBrush dot(CrColor(st.accent, 255));
            const float dr = static_cast<float>(S(3));
            g.FillEllipse(&dot, bcx - dr, bcy - dr, dr * 2.f, dr * 2.f);
          }
        }
        const float tx = bx + badge + static_cast<float>(S(8));
        const float tw = (std::max)(1.f, fw - pad_x - tx);
        g.DrawString(time_buf, -1, &f_time,
                     Gdiplus::RectF(tx, pad_y, tw, static_cast<float>(S(20))),
                     &fmt_l, &ink_main);
        g.DrawString(date_buf, -1, &f_date,
                     Gdiplus::RectF(tx + 1.f, pad_y + S(20), tw,
                                    static_cast<float>(S(14))),
                     &fmt_l, &ink_muted);
      }

      // 行胶囊底（A 版）：常态去框极淡 wash+发丝，hover accent 淡晕+
      // 抬升投影，pressed 再深一档（此前 pressed_slot_ 只做命中判定、
      // 从不绘制，按下与 hover 无区别），选中 accent 渐变+光泽，
      // 选中+pressed 以 on_accent 内环确认。圆角恒半高（全胶囊）。
      auto pill = [&](float rx, float ry, float rw, float rh, bool selected,
                      bool hov, bool pressed) {
        const float prad = rh * 0.5f;
        Gdiplus::GraphicsPath bp;
        AddRoundRectPath(&bp, rx, ry, rw, rh, prad);
        if (selected) {
          Gdiplus::LinearGradientBrush grad(Gdiplus::PointF(0.f, ry),
                                            Gdiplus::PointF(0.f, ry + rh),
                                            acc_hi, acc_lo);
          g.FillPath(&grad, &bp);
          const Gdiplus::GraphicsState gs = g.Save();
          g.SetClip(&bp, Gdiplus::CombineModeIntersect);
          // 光泽 64→40：白光泽叠在渐变顶端会把浅色主题白字对比
          // 再压低一截（见 acc_hi 口径），40 仍保留玻璃感。
          GlossTop(g, rx, ry, rw, rh, 40, 0.55f);
          g.Restore(gs);
          Gdiplus::Pen rim(Gdiplus::Color(160, acc_lo.GetR(), acc_lo.GetG(),
                                          acc_lo.GetB()),
                           0.8f * u);
          g.DrawPath(&rim, &bp);
          if (pressed) {
            Gdiplus::GraphicsPath inner;
            AddRoundRectPath(&inner, rx + 1.5f * u, ry + 1.5f * u,
                             rw - 3.f * u, rh - 3.f * u,
                             (rh - 3.f * u) * 0.5f);
            Gdiplus::Pen inner_rim(CrColor(pal.on_accent, 200), 1.2f * u);
            g.DrawPath(&inner_rim, &inner);
          }
        } else if (hov || pressed) {
          SoftShadow(g, rx, ry, rw, rh, prad, Gdiplus::Color(255, 30, 45, 70),
                     pressed ? 56 : 44, 6.f * u, 2.5f * u, 0.f);
          Gdiplus::SolidBrush wash(CrColor(
              st.accent, pressed ? (light ? 88 : 104) : (light ? 52 : 68)));
          g.FillPath(&wash, &bp);
          Gdiplus::Pen rim(CrColor(st.accent, pressed ? 210 : 150),
                           (pressed ? 1.2f : 0.9f) * u);
          g.DrawPath(&rim, &bp);
        } else {
          Gdiplus::SolidBrush wash(ArgbColor(
              theme_surface::WithAlpha(pal.plate, light ? 34 : 30)));
          g.FillPath(&wash, &bp);
          Gdiplus::Pen rim(CrColor(st.title, light ? 26 : 44), 0.75f * u);
          g.DrawPath(&rim, &bp);
        }
      };

      int last_page_bottom = 0;
      int last_folder_bottom = 0;
      for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
        const HitSlot& hs = slots_[static_cast<size_t>(i)];
        const bool hov = (i == hover_slot_);
        // 按下后拖出槽位即撤销按压视觉（hover 已离开），抬起不触发
        // 的语义与视觉一致。
        const bool pressed = (i == pressed_slot_) && hov;
        const RECT& r = hs.rc;
        const float rx = static_cast<float>(r.left - S(kShadowL));
        const float ry = static_cast<float>(r.top - S(kShadowT));
        const float rw = static_cast<float>(r.right - r.left);
        const float rh = static_cast<float>(r.bottom - r.top);
        const float cy = ry + rh * 0.5f;

        if (hs.kind == SlotKind::Page) {
          last_page_bottom = r.bottom - S(kShadowT);
          const bool on = (hs.index == current_page_);
          pill(rx, ry, rw, rh, on, hov, pressed);
          const float isz = static_cast<float>(S(13));
          DrawFolderIcon(g, rx + static_cast<float>(S(7)), cy - isz * 0.5f,
                         isz,
                         on ? CrColor(pal.on_accent, 255)
                            : CrColor(st.accent, 235),
                         1.35f * u);
          const std::wstring lbl =
              hs.index < static_cast<int>(page_names_.size())
                  ? page_names_[static_cast<size_t>(hs.index)]
                  : Tr("island_page_fallback");
          const float text_x = rx + static_cast<float>(S(26));
          // 右预留与文件夹行统一 S(8)；仅选中页为右端圆点让 S(16)，
          // 未选中长页名不再无谓提前省略。
          const float text_w = (std::max)(
              1.f, rx + rw - text_x - static_cast<float>(S(on ? 16 : 8)));
          g.DrawString(lbl.c_str(), -1, &f_page,
                       Gdiplus::RectF(text_x, ry, text_w, rh), &fmt_l,
                       on ? &on_accent_ink : &ink_main);
          if (on) {  // 选中小圆点（右端）
            const float dr = (std::max)(1.6f, static_cast<float>(S(2)));
            Gdiplus::SolidBrush dot(CrColor(pal.on_accent, 220));
            g.FillEllipse(&dot, rx + rw - static_cast<float>(S(10)) - dr,
                          cy - dr, dr * 2.f, dr * 2.f);
          }
        } else if (hs.kind == SlotKind::Folder && hs.index >= 0 &&
                   hs.index < static_cast<int>(folders_.size())) {
          last_folder_bottom = r.bottom - S(kShadowT);
          pill(rx, ry, rw, rh, false, hov, pressed);
          const float isz = static_cast<float>(S(13));
          DrawFolderIcon(g, rx + static_cast<float>(S(7)), cy - isz * 0.5f,
                         isz, CrColor(st.accent, 235), 1.35f * u);
          const float text_x = rx + static_cast<float>(S(26));
          const float text_w =
              (std::max)(1.f, rx + rw - text_x - static_cast<float>(S(8)));
          g.DrawString(folders_[static_cast<size_t>(hs.index)].name.c_str(), -1,
                       &f_page, Gdiplus::RectF(text_x, ry, text_w, rh), &fmt_l,
                       &ink_main);
        } else if (hs.kind == SlotKind::Tool && hs.index >= 0 &&
                   hs.index < static_cast<int>(tools_.size())) {
          pill(rx, ry, rw, rh, false, hov, pressed);
          const float box = static_cast<float>(S(12));
          DrawToolIcon(g, tools_[static_cast<size_t>(hs.index)].id,
                       rx + static_cast<float>(S(7)), cy - box * 0.5f,
                       box / 12.f, CrColor(st.accent, 255));
          const float text_x = rx + static_cast<float>(S(22));
          const float text_w =
              (std::max)(1.f, rx + rw - text_x - static_cast<float>(S(4)));
          g.DrawString(tools_[static_cast<size_t>(hs.index)].label.c_str(), -1,
                       &f_tool, Gdiplus::RectF(text_x, ry, text_w, rh), &fmt_l,
                       &ink_main);
        }
        if (keyboard_pinned_ && i == keyboard_slot_) {
          // Keyboard cursor: solid ring inset 1px, distinct from the
          // hover wash. On the selected page the fill IS accent, so an
          // accent ring vanished exactly where the cursor starts
          // (ToggleKeyboardExpand parks it on the current page) — use
          // on_accent ink there, accent elsewhere.
          const bool on_selected = hs.kind == SlotKind::Page &&
                                   hs.index == current_page_;
          Gdiplus::GraphicsPath ring;
          AddRoundRectPath(&ring, rx + 1.f * u, ry + 1.f * u,
                           rw - 2.f * u, rh - 2.f * u,
                           (rh - 2.f * u) * 0.5f);
          Gdiplus::Pen ring_pen(
              CrColor(on_selected ? pal.on_accent : st.accent, 255),
              2.f * u);
          g.DrawPath(&ring_pen, &ring);
        }
      }

      // 分隔（A 版）：两端渐隐线 + 中央母题（环点/印章点/刻度三点；
      // 暮金金线+铆钉、深海波纹保留材质语言，同样渐隐）。
      auto draw_sep = [&](float sep_y) {
        const float x0 = pad_x + static_cast<float>(S(6));
        const float x1 = fw - pad_x - static_cast<float>(S(6));
        const float cx = (x0 + x1) * 0.5f;
        const Gdiplus::Color dc = ArgbColor(st.decor_color);
        if (st.decor == FenceDecor::kWave) {
          const int steps = (std::max)(16, static_cast<int>((x1 - x0) / 3.f));
          for (int i = 0; i < steps; ++i) {
            const float t0 = static_cast<float>(i) / steps;
            const float t1 = static_cast<float>(i + 1) / steps;
            const float xa = x0 + (x1 - x0) * t0;
            const float xb = x0 + (x1 - x0) * t1;
            const float ya = sep_y + static_cast<float>(S(2)) *
                                         std::sin((xa - x0) /
                                                  static_cast<float>(S(16)) *
                                                  6.28318f);
            const float yb = sep_y + static_cast<float>(S(2)) *
                                         std::sin((xb - x0) /
                                                  static_cast<float>(S(16)) *
                                                  6.28318f);
            const int a = static_cast<int>(
                dc.GetA() * std::sin(3.14159f * (t0 + t1) * 0.5f));
            Gdiplus::Pen pen(
                Gdiplus::Color(static_cast<BYTE>(a), dc.GetR(), dc.GetG(),
                               dc.GetB()),
                1.4f * u);
            pen.SetStartCap(Gdiplus::LineCapRound);
            pen.SetEndCap(Gdiplus::LineCapRound);
            g.DrawLine(&pen, xa, ya, xb, yb);
          }
          return;
        }
        const bool gold = st.decor == FenceDecor::kRivetsGoldLine;
        const Gdiplus::Color line_c =
            gold ? dc : CrColor(st.accent, 120);
        const Gdiplus::Color trans(0, line_c.GetR(), line_c.GetG(),
                                   line_c.GetB());
        Gdiplus::LinearGradientBrush line(Gdiplus::PointF(x0, sep_y),
                                          Gdiplus::PointF(x1, sep_y), trans,
                                          trans);
        Gdiplus::Color cols[3] = {
            trans,
            Gdiplus::Color(gold ? static_cast<BYTE>(170) : line_c.GetA(),
                           line_c.GetR(), line_c.GetG(), line_c.GetB()),
            trans};
        Gdiplus::REAL pos[3] = {0.f, 0.5f, 1.f};
        line.SetInterpolationColors(cols, pos, 3);
        Gdiplus::Pen pen(&line, 1.f * u);
        g.DrawLine(&pen, x0, sep_y, x1, sep_y);
        if (gold) {
          Gdiplus::SolidBrush rivet(dc);
          const float rr2 = static_cast<float>(S(3));
          g.FillEllipse(&rivet, cx - rr2, sep_y - rr2, rr2 * 2.f, rr2 * 2.f);
          Gdiplus::SolidBrush glint(Gdiplus::Color(255, 255, 240, 205));
          g.FillEllipse(&glint, cx - rr2 * 0.35f, sep_y - rr2 * 0.55f,
                        rr2 * 0.7f, rr2 * 0.7f);
        } else if (st.title_dot == FenceTitleDot::kSeal) {
          Gdiplus::SolidBrush seal(CrColor(st.accent, 255));
          const float ss = static_cast<float>(S(6));
          Gdiplus::GraphicsPath sp;
          AddRoundRectPath(&sp, cx - ss * 0.5f, sep_y - ss * 0.5f, ss, ss,
                           2.f * u);
          g.FillPath(&seal, &sp);
        } else if (st.decor == FenceDecor::kCornerTicks) {
          for (int dxi = -1; dxi <= 1; ++dxi) {
            const float rr2 = dxi == 0 ? 1.7f * u : 1.2f * u;
            Gdiplus::SolidBrush dot(
                CrColor(st.accent, dxi == 0 ? 235 : 150));
            g.FillEllipse(&dot, cx + dxi * static_cast<float>(S(7)) - rr2,
                          sep_y - rr2, rr2 * 2.f, rr2 * 2.f);
          }
        } else {  // 环点（云白/琉璃/其余）
          Gdiplus::Pen ring(CrColor(st.accent, 230), 1.2f * u);
          const float ss = static_cast<float>(S(7));
          g.DrawEllipse(&ring, cx - ss * 0.5f, sep_y - ss * 0.5f, ss, ss);
          Gdiplus::SolidBrush dot(CrColor(st.accent, 255));
          g.FillEllipse(&dot, cx - 1.5f * u, sep_y - 1.5f * u, 3.f * u,
                        3.f * u);
        }
      };
      if (last_page_bottom > 0 && (!folders_.empty() || !tools_.empty())) {
        draw_sep(static_cast<float>(last_page_bottom + S(kSepGap) / 2));
      }
      if (last_folder_bottom > 0 && !tools_.empty()) {
        draw_sep(static_cast<float>(last_folder_bottom + S(kSepGap) / 2));
      }
    }
    g.Restore(st_clip);

    // 双层边缘光（A 版）：外发丝（edge_color alpha+30）+ 顶部内亮线 +
    // 底部内阴影线；深海辉光边保留外晕。内容之后描边不被行覆盖。
    {
      if (st.edge == FenceEdge::kGlow) {
        Gdiplus::Pen halo(ArgbColor(theme_surface::WithAlpha(st.edge_color, 44)),
                          2.5f * u);
        g.DrawPath(&halo, &card);
      }
      const int rim_a = (std::min)(
          255, theme_surface::AlphaOf(st.edge_color) + 30);
      Gdiplus::Pen rim(ArgbColor(theme_surface::WithAlpha(st.edge_color, rim_a)),
                       0.9f * u);
      g.DrawPath(&rim, &card);
      const float inset = 1.2f * u;
      const float r2 = (std::max)(1.f, rad - inset);
      Gdiplus::Pen top_pen(Gdiplus::Color(light ? 150 : 90, 255, 255, 255),
                           0.85f * u);
      top_pen.SetStartCap(Gdiplus::LineCapRound);
      top_pen.SetEndCap(Gdiplus::LineCapRound);
      g.DrawArc(&top_pen, 0.5f + inset, 0.5f + inset, r2 * 2.f, r2 * 2.f,
                180.f, 90.f);
      g.DrawLine(&top_pen, 0.5f + inset + r2, 0.5f + inset,
                 0.5f + fw - inset - r2, 0.5f + inset);
      g.DrawArc(&top_pen, 0.5f + fw - inset - r2 * 2.f, 0.5f + inset,
                r2 * 2.f, r2 * 2.f, 270.f, 90.f);
      Gdiplus::Pen bot_pen(Gdiplus::Color(light ? 30 : 80, 0, 0, 0),
                           1.05f * u);
      bot_pen.SetStartCap(Gdiplus::LineCapRound);
      bot_pen.SetEndCap(Gdiplus::LineCapRound);
      g.DrawLine(&bot_pen, 0.5f + inset + r2, 0.5f + fh - inset,
                 0.5f + fw - inset - r2, 0.5f + fh - inset);
    }
  }

  // 32bpp ULW_ALPHA 条件预乘 Alpha 修正
  {
    auto* px = static_cast<uint32_t*>(layer_bits_);
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < total; ++i) {
      const uint32_t c = px[i];
      const uint32_t a = (c >> 24) & 0xFFu;
      if (a == 0) {
        px[i] = 0;
      } else if (a < 255) {
        uint32_t r = (c >> 16) & 0xFFu;
        uint32_t g_ch = (c >> 8) & 0xFFu;
        uint32_t b = c & 0xFFu;
        if (r > a || g_ch > a || b > a) {
          r = (r * a + 127u) / 255u;
          g_ch = (g_ch * a + 127u) / 255u;
          b = (b * a + 127u) / 255u;
          px[i] = (a << 24) | (r << 16) | (g_ch << 8) | b;
        }
      }
    }
  }

  HDC screen = GetDC(nullptr);
  if (!screen) return;
  POINT origin{wr.left, wr.top};
  SIZE sz{w, h};
  POINT src{0, 0};
  BLENDFUNCTION blend{};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateOverlayLayered(hwnd_, screen, &origin, &sz, layer_dc_, &src, 0, &blend,
                       ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

void DynamicIsland::ReleaseLayerBuffer() {
  if (layer_dc_ && layer_old_) {
    SelectObject(layer_dc_, layer_old_);
    layer_old_ = nullptr;
  }
  if (layer_dib_) {
    DeleteObject(layer_dib_);
    layer_dib_ = nullptr;
  }
  if (layer_dc_) {
    DeleteDC(layer_dc_);
    layer_dc_ = nullptr;
  }
  layer_bits_ = nullptr;
  layer_w_ = 0;
  layer_h_ = 0;
}

bool DynamicIsland::EnsureLayerBuffer(int w, int h) {
  if (w <= 0 || h <= 0) return false;
  if (layer_dc_ && layer_dib_ && layer_bits_ && layer_w_ == w && layer_h_ == h) {
    return true;
  }
  ReleaseLayerBuffer();
  HDC screen = GetDC(nullptr);
  if (!screen) return false;
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!mem || !dib || !bits) {
    if (dib) DeleteObject(dib);
    if (mem) DeleteDC(mem);
    return false;
  }
  layer_old_ = SelectObject(mem, dib);
  layer_dc_ = mem;
  layer_dib_ = dib;
  layer_bits_ = bits;
  layer_w_ = w;
  layer_h_ = h;
  return true;
}
