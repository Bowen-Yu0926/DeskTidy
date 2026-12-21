#pragma once

#include <Windows.h>
#include <cstdint>

#include <functional>
#include <string>
#include <vector>

struct FenceStylePreset;

namespace Gdiplus {
class Font;
class FontFamily;
class StringFormat;
}

// 屏幕右侧边缘液态玻璃灵动岛（合并原顶部灵动岛 + 右侧分页条，严格桌面层永不置顶）。
// 收起态：贴齐右缘的纤薄胶囊指示条；悬停展开：时间 + 全部分页切换 + 快捷工具。
class DynamicIsland {
 public:
  struct ToolEntry {
    std::wstring id;
    std::wstring label;
  };
  struct FolderEntry {
    std::wstring name;
    std::wstring path;
  };
  using ActionFn = std::function<void()>;
  using ToolFn = std::function<void(const std::wstring& tool_id)>;
  using FolderFn = std::function<void(const std::wstring& path)>;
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
  // 视觉岛体矩形（屏幕坐标）：窗体含一圈透明投影边距，岛体在其内。
  // 外部锚点（EntryAnchorRect）用它，避免投影边距带偏放置位置。
  RECT VisualRect() const;

  void SetPages(const std::vector<std::wstring>& page_names, int current_page);
  void SetFolders(std::vector<FolderEntry> folders);
  void SetTools(std::vector<ToolEntry> tools);
  void SetCurrentPage(int current_page);
  // 配色跟随分区预设（与宠物 Dock 页签同源，见 App::ApplyChromeTheme）：
  // 底色渐变/强调色/文字/底衬/描边全部从预设派生，不再跟随 UI 主题明暗。
  // 指针指向静态预设表或变色龙运行时预设（后者原地刷新，故每次调用都重绘）。
  void SetFenceStyle(const FenceStylePreset* preset);
  void SetAnchorY(int y);
  void AttachToDesktopLayer();
  void RefreshLayer();
  // Keyboard entry (AUDIT5 A2): the island hotkey pins the island open
  // with a keyboard slot cursor (arrows/Tab move, Enter activates, Esc
  // collapses). Returns false when the island is not showing (pet page
  // mode / desktop icons shown) so the caller can toast instead.
  // HandleKeyboardKey runs on the island's own message queue (the App
  // LL hook posts WM_APP+62; callbacks never run inside the hook).
  bool ToggleKeyboardExpand();
  bool KeyboardModeActive() const { return keyboard_pinned_; }
  void HandleKeyboardKey(UINT vk, bool shift);

  void SetOnSelectPage(PageFn fn) { on_select_page_ = std::move(fn); }
  void SetOnFolder(FolderFn fn) { on_folder_ = std::move(fn); }
  void SetOnTool(ToolFn fn) { on_tool_ = std::move(fn); }
  void SetOnHideRequested(ActionFn fn) { on_hide_ = std::move(fn); }
  void SetOnAnchorChanged(AnchorFn fn) { on_anchor_changed_ = std::move(fn); }

 private:
  enum class SlotKind { Page, Folder, Tool };
  struct HitSlot {
    SlotKind kind = SlotKind::Page;
    int index = 0;  // page / folder / tool index
    RECT rc{};
  };

  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Present();
  // GDI+ fonts/formats cached per DPI (Present runs every 16ms while the
  // island expands/collapses; rebuilding them per frame was pure churn).
  void EnsureFonts();
  void ReleaseFonts();
  Gdiplus::FontFamily* font_family_ = nullptr;
  Gdiplus::Font* font_time_ = nullptr;  // 16 bold
  Gdiplus::Font* font_date_ = nullptr;  // 10 regular
  Gdiplus::Font* font_page_ = nullptr;  // 11 bold (also tool labels)
  Gdiplus::Font* font_seal_ = nullptr;  // 10 bold
  Gdiplus::StringFormat* fmt_center_ = nullptr;
  Gdiplus::StringFormat* fmt_left_ = nullptr;
  int font_dpi_ = 0;
  void UpdateGeometry();
  void RebuildSlots(int w, int h);
  void ActivateSlot(int slot);
  void EndKeyboardMode(bool collapse);
  void KickAnim(float target);
  void TickAnim();
  int HitTestSlot(int x, int y) const;
  int ComputeFullHeight() const;
  void ReleaseLayerBuffer();
  bool EnsureLayerBuffer(int w, int h);
  int S(int px) const;

  HWND hwnd_ = nullptr;
  bool want_visible_ = false;
  const FenceStylePreset* preset_ = nullptr;  // null → DefaultFenceStyle()
  uint32_t preset_fp_ = 0;  // theme_surface::Fingerprint guard
  bool dragging_ = false;
  bool drag_moved_ = false;
  int drag_start_y_ = 0;
  int drag_origin_top_ = 0;
  int anchor_y_ = -1;
  int dpi_ = 96;
  float expand_t_ = 0.f;
  float expand_target_ = 0.f;
  int hover_slot_ = -1;
  bool keyboard_pinned_ = false;
  int keyboard_slot_ = -1;
  int pressed_slot_ = -1;
  bool pressed_collapsed_ = false;

  std::vector<std::wstring> page_names_{L"工作", L"文档"};
  int current_page_ = 0;
  std::vector<FolderEntry> folders_;
  std::vector<ToolEntry> tools_;
  std::vector<HitSlot> slots_;

  PageFn on_select_page_;
  FolderFn on_folder_;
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
