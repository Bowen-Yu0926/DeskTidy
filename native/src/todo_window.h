#pragma once

#include <Windows.h>
#include <cstdint>

#include <memory>
#include <string>
#include <vector>

struct FenceStylePreset;

class TodoWindow {
 public:
  struct Item {
    bool done = false;
    std::wstring text;
    // Python todos.json interop (id / created_at) — kept but not shown in UI.
    std::string id;
    std::string created_at;
    // Unknown JSON fields preserved verbatim (raw "key":value fragments).
    std::vector<std::string> extra;
  };

  ~TodoWindow() { Destroy(); }
  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  // Show with placement: when not pinned, pick a spot near `anchor`
  // (pet/island/cursor entry rect, may be nullptr) that avoids covering
  // `obstacles` (visible fence rects). When pinned (user dragged it or
  // toggled the pin), keep the saved spot, only clamped into a visible
  // work area. Placement runs on the hidden→visible transition only.
  void ShowPlaced(const RECT* anchor, const std::vector<RECT>& obstacles);
  void Hide();
  // Match Python DesktopTodoWidget theme palette (settings ui_theme).
  void ApplyUiTheme(const std::string& ui_theme);
  // 成套主题联动：卡片底/字/accent 从预设派生（页面侧 card 以
  // 0.88 alpha 呈现，完成态语义绿保留）；隐藏期切换下次 PushState
  // 读最新预设。
  void ApplyFenceStyle(const FenceStylePreset* preset);
  HWND Hwnd() const { return hwnd_; }

 private:
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  bool CreateWebView();
  void DestroyWebView();
  void ResizeWebView();
  void NavigateHome();
  void PushState();
  void OnWebMessage(const std::wstring& json);
  void Load();
  void Save();
  void LoadGeo();
  void PersistGeo();
  void PlaceForShow(const RECT* anchor, const std::vector<RECT>& obstacles);

  HWND hwnd_ = nullptr;
  HWND host_ = nullptr;
  void* controller_ = nullptr;
  void* webview_ = nullptr;
  bool web_available_ = false;
  bool web_init_in_flight_ = false;
  bool web_ready_ = false;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  bool dragging_ = false;
  POINT drag_origin_{};
  POINT win_origin_{};
  std::vector<Item> items_;
  std::string ui_theme_ = "mist";
  const FenceStylePreset* preset_ = nullptr;
  uint32_t preset_fp_ = 0;  // theme_surface::Fingerprint guard
  bool dirty_ = false;
  bool loaded_ = false;
  // 钉住：拖动即钉住（沿用待办原有 geo 持久化口径），标题栏钉子
  // 开关可解除；未钉住时每次打开自动避开分区重新选位。
  bool pinned_ = false;
};
