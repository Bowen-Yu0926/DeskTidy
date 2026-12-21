#pragma once

#include <Windows.h>

#include "security_guards.h"
#include <cstdint>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct FenceStylePreset;

class SearchWindow {
 public:
  struct SearchSharedState {
    std::atomic<unsigned> gen{0};
    std::atomic<bool> alive{true};
  };

  ~SearchWindow() { Destroy(); }
  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  void Hide();
  // Push current UI theme vars to the overlay page (light/dark follow).
  void ApplyUiTheme(const std::string& ui_theme);
  // 成套主题联动：窗体底/输入框/选中行/高亮/文字从预设派生
  // （底 alpha 下限 232 保可读），隐藏期切换下次 Show 读最新预设。
  void ApplyFenceStyle(const FenceStylePreset* preset);
  HWND Hwnd() const { return hwnd_; }
  // 结果元数据（大小/修改时间/目录）：搜索线程 stat 后随结果下发，
  // UI 线程不 stat，避免结果多时卡顿。size=-1/mtime=0 表示未知。
  struct ResultMeta {
    int64_t size = -1;
    int64_t mtime = 0;  // Unix 秒
    bool is_dir = false;
  };
  struct Options {
    bool desktop = true;
    bool documents = true;
    bool downloads = true;
    // Scope when no disk chip is picked: true → all fixed drives,
    // false → only the enabled Desktop/Documents/Downloads folders above.
    // Picked chips always narrow the search to exactly those drives.
    bool all_drives = false;
    int max_results = 50;
    int max_depth = 12;
    bool include_open_folders = true;
    bool include_hidden = false;
    int threads = 2;
  };
  void SetOptions(const Options& opt) {
    options_ = opt;
    if (options_.threads < 1) {
      options_.threads = 1;
    }
    if (options_.threads > 64) {
      options_.threads = 64;
    }
    // 勾选磁盘芯片则仅搜索指定磁盘；未勾选时按设置范围（all_drives 开
    // → 全部固定磁盘，关 → 启用的桌面/文档/下载目录），不预勾选芯片。
    // 设置在外部被改动后，残留芯片不能把旧范围复活：关全部磁盘时清掉
    // 「全选」残留，开全部磁盘时清掉「部分勾选」残留（否则下一次搜索的
    // NotifyAllDrivesPref 会把设置又翻回去）。一致状态（全选+开、
    // 部分+关）保留芯片。
    if (!selected_drives_.empty()) {
      const auto all = EnumFixedDriveLetters();
      bool covers_all = !all.empty();
      for (const auto& letter : all) {
        bool found = false;
        for (const auto& sel : selected_drives_) {
          if (sel == letter) {
            found = true;
            break;
          }
        }
        if (!found) {
          covers_all = false;
          break;
        }
      }
      if ((!options_.all_drives && covers_all) ||
          (options_.all_drives && !covers_all)) {
        selected_drives_.clear();
      }
    }
  }
  void SetOnPathReplaced(
      std::function<void(const std::wstring&, const std::wstring&)> fn) {
    on_path_replaced_ = std::move(fn);
  }
  void SetOnRemoved(std::function<void(const std::wstring&)> fn) {
    on_removed_ = std::move(fn);
  }
  void SetOnAllDrivesChanged(std::function<void(bool)> fn) {
    on_all_drives_ = std::move(fn);
  }
  static std::vector<std::wstring> EnumFixedDriveLetters();

 private:
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
  bool CreateWebView();
  void DestroyWebView();
  // Host brushes + WebView2 DefaultBackgroundColor follow the UI theme
  // (dark first frame must not flash the old hardcoded light fill).
  void ApplyHostTheme();
  // (Re)register the document-created theme pre-inject script when the
  // theme changed since the last registration.
  void RefreshThemePreInject();
  void ResizeWebView();
  void NavigateHome();
  void PushState(const std::wstring& status = {});
  void PushProgress(int pct, const std::wstring& status,
                    const std::vector<std::wstring>* live_items = nullptr);
  void OnWebMessage(const std::wstring& json);
  void RunSearch(const std::wstring& needle);
  // expected_path is the path the user actually clicked; index alone is
  // not trusted because a results refresh can interleave with the click
  // and shift indices onto a different file.
  void OpenAt(int index, const std::wstring& expected_path);
  void RevealAt(int index, const std::wstring& expected_path);
  void ContextAt(int index, const std::wstring& expected_path, int screen_x,
                 int screen_y);
  void ParseTypesFromJson(const std::wstring& json);
  std::vector<std::wstring> ResolvedExtensions() const;
  std::vector<std::wstring> BuildRoots() const;
  void NotifyAllDrivesPref();

  HWND hwnd_ = nullptr;
  HWND host_ = nullptr;
  void* controller_ = nullptr;
  void* webview_ = nullptr;
  int64_t msg_token_ = 0;
  int64_t nav_token_ = 0;
  std::wstring theme_script_id_;
  std::string theme_script_theme_;
  const FenceStylePreset* preset_ = nullptr;
  uint32_t preset_fp_ = 0;  // theme_surface::Fingerprint guard
  bool preset_pushed_ = false;  // ExecuteScript landed while web-ready
  int pending_ctx_index_ = -1;
  std::wstring pending_ctx_path_;
  POINT pending_ctx_pt_{};
  bool web_available_ = false;
  bool web_ready_ = false;
  // Hide/minimize TrySuspend state (webview_guard.h).
  std::shared_ptr<secguard::WebSuspendState> suspend_state_ =
      std::make_shared<secguard::WebSuspendState>();
  // Set while the async WebView2 environment/controller creation is in flight,
  // so a second Show() does not start a duplicate init and leak the first.
  bool web_init_in_flight_ = false;
  bool dragging_ = false;
  POINT drag_origin_{};
  POINT win_origin_{};
  std::wstring query_;
  std::vector<std::wstring> results_;
  std::vector<ResultMeta> results_meta_;  // 与 results_ 等长同步
  std::vector<std::wstring> type_filters_;
  // Drive letters without colon, e.g. L"C". Non-empty = only these
  // drives; empty = settings scope (all_drives / user folders).
  std::vector<std::wstring> selected_drives_;
  Options options_;
  std::shared_ptr<SearchSharedState> shared_state_ =
      std::make_shared<SearchSharedState>();
  bool searching_ = false;
  int progress_pct_ = 0;
  std::function<void(const std::wstring&, const std::wstring&)> on_path_replaced_;
  std::function<void(const std::wstring&)> on_removed_;
  std::function<void(bool)> on_all_drives_;
};
