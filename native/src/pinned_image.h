#pragma once

#include <Windows.h>

#include <memory>
#include <string>

constexpr UINT kMsgPrunePins = WM_APP + 62;

class PinnedImage {
 public:
  PinnedImage();
  ~PinnedImage();

  bool Create(HINSTANCE instance, const std::wstring& path, HWND owner = nullptr);
  bool CreateFromHBitmap(HINSTANCE instance, HBITMAP hbmp, const std::wstring& cache_path = L"", HWND owner = nullptr);
  void Destroy();
  void Show();
  HWND Hwnd() const { return hwnd_; }
  const std::wstring& Path() const { return path_; }
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);

 private:
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Paint(HDC hdc);
  void ApplyAlpha();
  void ShowContextMenu(POINT screen);
  void SaveAs();
  void CopyToClipboard();
  void Zoom(float factor, POINT anchor_screen);
  void ResetZoom();
  int GetCloseBtnSize(int* out_margin = nullptr) const;
  bool InCloseButton(POINT client) const;
  void FreeDoubleBuffer();

  HWND hwnd_ = nullptr;
  HWND owner_ = nullptr;
  HBITMAP bmp_ = nullptr;
  HBITMAP scaled_bmp_ = nullptr;
  int cache_w_ = 0;
  int cache_h_ = 0;
  int orig_w_ = 0;
  int orig_h_ = 0;
  float zoom_ = 1.0f;
  BYTE alpha_ = 255;
  std::wstring path_;
  bool dragging_ = false;
  POINT drag_offset_{};
  bool close_hover_ = false;

  HDC mem_dc_ = nullptr;
  HBITMAP mem_bmp_ = nullptr;
  HGDIOBJ old_mem_bmp_ = nullptr;
  int mem_w_ = 0;
  int mem_h_ = 0;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};
