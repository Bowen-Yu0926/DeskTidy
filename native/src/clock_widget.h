#pragma once

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <string>

struct FenceStylePreset;

namespace Gdiplus {
class Font;
class FontFamily;
class StringFormat;
}

// 桌面层液态玻璃时钟与倒数日挂件（纯 Win32 + GDI+ ULW，严格桌面层永不置顶）。
class ClockWidget {
 public:
  using MovedFn = std::function<void(int x, int y)>;
  using CountdownFn =
      std::function<void(const std::wstring& title, const std::wstring& date)>;
  using HideFn = std::function<void()>;

  ~ClockWidget() { Destroy(); }
  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  void Hide();
  void SetVisible(bool on);
  bool IsVisible() const { return want_visible_; }
  HWND Hwnd() const { return hwnd_; }

  void SetPosition(int x, int y);
  void SetLightTheme(bool light);
  // 成套主题联动：底/字/accent 从预设派生（island_alpha 面），
  // 覆盖 SetLightTheme 的明暗二分；隐藏期切换显示时读最新预设。
  void SetFenceStyle(const FenceStylePreset* preset);
  void SetCountdown(const std::wstring& title, const std::wstring& date_ymd);
  void AttachToDesktopLayer();
  void RefreshLayer();

  void SetOnMoved(MovedFn fn) { on_moved_ = std::move(fn); }
  void SetOnCountdownChanged(CountdownFn fn) {
    on_countdown_changed_ = std::move(fn);
  }
  void SetOnHideRequested(HideFn fn) { on_hide_ = std::move(fn); }

 private:
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Present();
  // GDI+ fonts/formats cached per DPI (Present runs every second; rebuilding
  // the family probe + 4 fonts per tick was needless churn).
  void EnsureFonts();
  void ReleaseFonts();
  Gdiplus::FontFamily* font_family_ = nullptr;
  Gdiplus::Font* font_time_ = nullptr;
  Gdiplus::Font* font_sec_ = nullptr;
  Gdiplus::Font* font_date_ = nullptr;
  Gdiplus::Font* font_countdown_ = nullptr;
  Gdiplus::StringFormat* fmt_left_ = nullptr;
  int font_dpi_ = 0;
  void ReleaseLayerBuffer();
  bool EnsureLayerBuffer(int w, int h);
  RECT HostWorkArea() const;
  int S(int px) const;
  void UpdateSizeForContent();
  void ShowContextMenu(POINT screen);

  HWND hwnd_ = nullptr;
  bool want_visible_ = false;
  bool light_theme_ = true;
  const FenceStylePreset* preset_ = nullptr;
  uint32_t preset_fp_ = 0;  // theme_surface::Fingerprint guard
  bool dragging_ = false;
  POINT drag_offset_{};
  int saved_x_ = 0;
  int saved_y_ = 0;
  bool has_saved_pos_ = false;
  int dpi_ = 96;
  std::wstring countdown_title_;
  std::wstring countdown_date_;

  MovedFn on_moved_;
  CountdownFn on_countdown_changed_;
  HideFn on_hide_;

  HDC layer_dc_ = nullptr;
  HBITMAP layer_dib_ = nullptr;
  HGDIOBJ layer_old_ = nullptr;
  void* layer_bits_ = nullptr;
  int layer_w_ = 0;
  int layer_h_ = 0;
};
