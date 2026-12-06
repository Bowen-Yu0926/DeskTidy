#pragma once

#include <Windows.h>

#include <functional>
#include <string>
#include <vector>

// 屏幕右侧边缘液态玻璃灵动岛（合并原顶部灵动岛 + 右侧分页条，严格桌面层永不置顶）。
// 收起态：贴齐右缘的纤薄胶囊指示条；悬停展开：时间 + 全部分页切换 + 快捷工具。
class DynamicIsland {
 public:
  struct ToolEntry {
    std::wstring id;
    std::wstring label;
  };
  using ActionFn = std::function<void()>;
  using ToolFn = std::function<void(const std::wstring& tool_id)>;
  using PageFn = std::function<void(int page_index)>;
  using AnchorFn = std::function<void(int y)>;

  ~DynamicIsland() { Destroy(); }
  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  void Hide();
  void SetVisible(bool on);
  bool IsVisible() const { return want_visible_; }
  HWND Hwnd() const { return hwnd_; }

  void SetPages(const std::vector<std::wstring>& page_names, int current_page);
  void SetTools(std::vector<ToolEntry> tools);
  void SetCurrentPage(int current_page);
  void SetLightTheme(bool light);
  void SetAnchorY(int y);
  void AttachToDesktopLayer();
  void RefreshLayer();

  void SetOnSelectPage(PageFn fn) { on_select_page_ = std::move(fn); }
  void SetOnTool(ToolFn fn) { on_tool_ = std::move(fn); }
  void SetOnHideRequested(ActionFn fn) { on_hide_ = std::move(fn); }
  void SetOnAnchorChanged(AnchorFn fn) { on_anchor_changed_ = std::move(fn); }

 private:
  struct HitSlot {
    bool is_page = true;
    int index = 0;  // page index 或 tool index (0=搜索,1=整理,2=待办,3=笔记)
    RECT rc{};
  };

  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Present();
  void UpdateGeometry();
  void RebuildSlots(int w, int h);
  void KickAnim(float target);
  void TickAnim();
  int HitTestSlot(int x, int y) const;
  int ComputeFullHeight() const;
  void ReleaseLayerBuffer();
  bool EnsureLayerBuffer(int w, int h);
  int S(int px) const;

  HWND hwnd_ = nullptr;
  bool want_visible_ = false;
  bool light_theme_ = true;
  bool dragging_ = false;
  bool drag_moved_ = false;
  int drag_start_y_ = 0;
  int drag_origin_top_ = 0;
  int anchor_y_ = -1;
  int dpi_ = 96;
  float expand_t_ = 0.f;
  float expand_target_ = 0.f;
  int hover_slot_ = -1;
  int pressed_slot_ = -1;
  bool pressed_collapsed_ = false;

  std::vector<std::wstring> page_names_{L"工作", L"文档"};
  int current_page_ = 0;
  std::vector<ToolEntry> tools_;
  std::vector<HitSlot> slots_;

  PageFn on_select_page_;
  ToolFn on_tool_;
  ActionFn on_hide_;
  AnchorFn on_anchor_changed_;

  HDC layer_dc_ = nullptr;
  HBITMAP layer_dib_ = nullptr;
  HGDIOBJ layer_old_ = nullptr;
  void* layer_bits_ = nullptr;
  int layer_w_ = 0;
  int layer_h_ = 0;
};
