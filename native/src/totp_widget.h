#pragma once

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct FenceStylePreset;

namespace Gdiplus {
class Font;
class FontFamily;
class StringFormat;
}

#include "totp.h"
#include "vault_totp_http.h"

// 桌面验证器悬浮卡片。
//
// 交互模型：
//   - 常驻桌面层的悬浮卡片（WS_POPUP + ULW 分层绘制 + SoftSeatToOwner）
//   - 列表展示全部验证器（超出可视行数时支持滚轮滚动），每行：头像 / 名称 / 验证码 / 倒计时环
//   - 点击某行复制验证码并提示 Toast
//   - 仅在可见时每秒刷新验证码与倒计时
//
// 数据来源：
//   - 已登录且已解锁：从 StarNav 异步拉取（secret 用主密钥解密）
//   - 未登录或未解锁：纯本地，经 DPAPI 加密存于 %LOCALAPPDATA%\DeskTidyNative\totp_local.json
class TotpWidget {
 public:
  using MovedFn = std::function<void(int x, int y)>;
  using HideFn = std::function<void()>;
  using ReloadFn = std::function<void()>;
  using AddFn = std::function<void()>;
  using ExportFn = std::function<void()>;

  ~TotpWidget() { Destroy(); }

  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  // Open next to an entry anchor (pet + bubble cluster / island / cursor):
  // beside the anchor on whichever side fits, bottom-aligned with it,
  // clamped into the anchor's work area. The old default (top-right,
  // work.top+160) read as "pops up somewhere up there" when the entry
  // sits at the pet's feet. Anchored position becomes the saved position.
  void ShowNear(const RECT& anchor);
  void Hide();
  // True shortly after the card became visible; lets the desktop-blank
  // handler ignore the tail of the very click that opened the card.
  bool RecentlyShown(ULONGLONG within_ms) const;
  void SetVisible(bool on);
  // Keyboard entry (AUDIT5 A2): hotkey-opened card takes focus, selects
  // the first visible row, Up/Down move the selection (search typing
  // still filters), Enter copies the selected code, Esc closes.
  // Mouse-opened cards keep the NOACTIVATE behaviour untouched.
  void FocusKeyboard();
  bool IsVisible() const {
    return want_visible_ || (hwnd_ && IsWindowVisible(hwnd_) != FALSE);
  }
  HWND Hwnd() const { return hwnd_; }

  void SetPosition(int x, int y);
  void SetLightTheme(bool light);
  // 成套主题联动：底/字/槽位/进度环从预设派生（bubble_alpha 面），
  // 验证码数字 title、进度环 accent、过期警示保留语义红。
  void SetFenceStyle(const FenceStylePreset* preset);
  void AttachToDesktopLayer();
  void RefreshLayer();

  // 重新加载数据：已登录且有主密钥时后台线程异步拉取云端，避免阻塞 UI；否则读本地。
  void Reload(const std::vector<BYTE>& master_key);

  // 批量追加。已登录时逐条上传，全部完成后只刷新一次列表
  //（逐条添加会变成 N 次 POST + N 次 GET）。
  // 返回成功写入的条数（含降级到本地的）。
  // degraded 非空时写入「云端失败、降级存本地」的条数，供调用方提示用户。
  int AddEntries(const std::vector<totp::OtpauthEntry>& entries,
                 const std::vector<BYTE>& master_key,
                 int* degraded = nullptr);

  using AddDoneFn = std::function<void(int saved, int degraded)>;
  // 异步批量追加：云端路径逐条 POST 是 N 次网络往返，同步跑在 UI
  // 线程会把整个程序冻住 N×RTT（网络差时每条重试最长数十秒）。
  // 云端上传移后台线程串行执行，降级条目由后台线程直接合并落盘
  //（程序中途退出也不丢），完成后回 UI 线程合并内存、刷新列表并
  // 回调 done（UI 线程）。纯本地路径无网络，仍同步完成并立即回调。
  // 并发调用排队串行，不交错上传。
  void AddEntriesAsync(const std::vector<totp::OtpauthEntry>& entries,
                       const std::vector<BYTE>& master_key,
                       AddDoneFn done);

  // 删除指定下标。
  bool RemoveAt(size_t index);
  // 导出快照：导出这一刻的全部条目。cloud=true 时后台重新拉取云端
  // 并与本地合并去重（之后新添加的账号也包含在内），完成后在 UI
  // 线程回调；拉取失败 cloud_ok=false，entries 只含本地条目，调用方
  // 必须让用户确认是否仅导出本地，绝不能静默冒充全部。cloud=false
  // （本机模式）只读本地文件，同步回调。local_complete=false 表示
  // 本地文件有读不出的条目，快照可能不完整，同样须经用户确认。
  struct ExportSnapshot {
    bool cloud_ok = false;
    bool cloud_complete = true;
    bool local_complete = true;
    std::vector<VaultHttpTotp> entries;
  };
  using ExportSnapshotFn = std::function<void(ExportSnapshot)>;
  // 已有导出拉取在途、正在导入或窗口未创建时返回 false（防重入）。
  bool FetchExportSnapshot(const std::vector<BYTE>& master_key, bool cloud,
                           ExportSnapshotFn done);
  // 导出全流程（账号→拉取→确认→保存）守卫：期间禁止删除/隐藏/
  // 重新加载，避免快照与面板状态被中途改动。由 App 在流程起止设置。
  void SetExporting(bool on) { exporting_ = on; }
  // 后台导入在途（含排队批次）：与导出同口径，期间禁止删除/登出/换号，
  // 防止导入线程用新会话 token + 旧账号主密钥把条目写进别的账号。
  bool Importing() const { return importing_ || !pending_adds_.empty(); }

  void SetOnMoved(MovedFn fn) { on_moved_ = std::move(fn); }
  void SetOnHideRequested(HideFn fn) { on_hide_ = std::move(fn); }
  void SetOnReloadRequested(ReloadFn fn) { on_reload_ = std::move(fn); }
  void SetOnAddRequested(AddFn fn) { on_add_ = std::move(fn); }
  void SetOnExportRequested(ExportFn fn) { on_export_ = std::move(fn); }

 private:
  struct AsyncLoadState {
    std::mutex mu;
    bool alive = true;
    uint64_t latest_gen = 0;
    uint64_t completed_gen = 0;
    bool ok = false;
    std::vector<VaultHttpTotp> items;
  };

  // 后台导入线程与 UI 线程之间的共享状态（与 AsyncLoadState 同口径：
  // 线程只捕获 shared_ptr + HWND，Destroy 后 alive=false 只丢回调，
  // 云端已上传/本地已落盘的数据不受影响）。
  struct AsyncAddState {
    std::mutex mu;
    bool alive = true;
    uint64_t latest_gen = 0;
    uint64_t completed_gen = 0;
    int saved = 0;
    int degraded = 0;
    std::vector<VaultHttpTotp> fallback;  // 云端失败降级、已落盘的条目
    std::vector<BYTE> key;                // 完成回 UI 后 Reload 用，用后清零
  };

  // 导出拉取的后台共享状态（同 AsyncLoadState 口径：线程只捕获
  // shared_ptr + HWND，Destroy 后 alive=false 只丢回调）。
  struct AsyncExportState {
    std::mutex mu;
    bool alive = true;
    uint64_t latest_gen = 0;
    uint64_t completed_gen = 0;
    bool ok = false;
    bool complete = false;
    std::vector<VaultHttpTotp> items;
  };

  struct PendingAdd {
    std::vector<totp::OtpauthEntry> entries;
    std::vector<BYTE> key;
    AddDoneFn done;
    // 入队时绑定的会话：启动/上传/回调时校验，登出/换号（代次或账号
    // 变化）后剩余条目只降级落本地，绝不写入新账号。
    uint64_t session_gen = 0;
    std::wstring account;  // 规范化登录名；空 = 本地模式
  };

  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Present();
  // GDI+ fonts/formats cached per DPI (Present runs every second and per
  // keystroke in the search box; rebuilding them per paint was pure churn).
  void EnsureFonts();
  void ReleaseFonts();
  Gdiplus::FontFamily* font_family_ = nullptr;
  Gdiplus::Font* font_search_ = nullptr;    // 13 regular
  Gdiplus::Font* font_title_ = nullptr;     // 17 bold (header title/badge)
  Gdiplus::Font* font_cnt_ = nullptr;       // 11 regular (status/group count/issuer/footer)
  Gdiplus::Font* font_grp_ = nullptr;       // 12 bold (group/buttons/ring seconds)
  Gdiplus::Font* font_name_ = nullptr;      // 15 bold (name/avatar/empty main)
  Gdiplus::Font* font_code_sm_ = nullptr;   // 20 bold (8-digit code)
  Gdiplus::Font* font_code_lg_ = nullptr;   // 24 bold (6-digit code)
  Gdiplus::StringFormat* fmt_left_ = nullptr;
  Gdiplus::StringFormat* fmt_center_ = nullptr;
  Gdiplus::StringFormat* fmt_right_ = nullptr;
  Gdiplus::StringFormat* fmt_right_nowrap_ = nullptr;
  Gdiplus::StringFormat* fmt_meas_ = nullptr;
  int font_dpi_ = 0;
  bool EnsureLayerBuffer(int w, int h);
  void ReleaseLayerBuffer();
  void Tick();
  void CopyCodeAt(size_t index);
  // Keyboard selection over the filtered display rows (entry indices,
  // group headers skipped). delta 0 = clamp/reselect first visible.
  void MoveKeyboardSelection(int delta);
  void EnsureKeyboardRowVisible();
  void ConfirmAndRemoveAt(size_t index);
  void ShowContextMenu(POINT screen, int hit_row);
  RECT HostWorkArea() const;
  int S(int px) const;
  int HeaderHeight() const;
  int SearchBarHeight() const;
  int ListTop() const;
  int RowHeight() const;
  int GroupHeight() const;
  int FooterHeight() const;
  int MaxBodyHeight() const;
  int ContentHeight() const;
  RECT AddButtonRect(int w) const;
  RECT ExportButtonRect(int w) const;
  RECT RowCopyRect(int row_top, int w, int scroll_pad_r) const;
  RECT RowDeleteRect(int row_top, int w, int scroll_pad_r) const;
  RECT SearchBoxRect(int w) const;
  RECT SearchClearRect(int w) const;
  void ClearSearch();
  void PositionImeWindow() const;
  size_t HitTestSearchCaret(int client_x, int w);
  void UpdateSizeForContent();
  void ClampScrollOffset();
  int HitTest(POINT client) const;
  int HitTestDeleteButton(POINT client) const;
  int HitTestCopyButton(POINT client) const;
  int HitTestHoverButton(POINT client, bool copy) const;
  struct DisplayRow {
    bool is_group = false;
    std::wstring group_name;
    int group_count = 0;
    size_t entry_index = 0;
    int y = 0;
    int h = 0;
  };
  void BuildDisplayRows(std::vector<DisplayRow>* out, int* total_h) const;
  void OnRemoteLoaded(uint64_t gen);
  // 把云端列表与本地条目合并（去重、保留本地独有条目）并落盘，
  // 更新 entries_；merged_out 非空时回填合并结果（导出快照用，
  // 不受随后 Reload 覆盖 entries_ 的影响）。
  void ApplyRemote(std::vector<VaultHttpTotp> remote,
                   std::vector<VaultHttpTotp>* merged_out);
  void OnExportLoaded(uint64_t gen);
  void StartNextAdd();
  void OnAddDone(uint64_t gen);

  void LoadLocal();
  // 确保磁盘上的本地条目已并入 entries_（云端路径不读本地文件，
  // 冷启动时 entries_ 里可能一条本地条目都没有）。已加载则直接返回。
  void EnsureLocalLoaded();
  // 全量覆盖写：磁盘内容以 entries_ 中的本地条目为准（删除必须用这个）。
  // local_loaded_ 为假时拒绝覆写，防止把磁盘上离线条目清空。
  // allow_empty 仅显式删除到空时传 true；其余路径空覆盖一律拦截。
  void SaveLocal(bool allow_empty = false);
  // 追加合并写：仅用于云端失败降级，避免覆盖磁盘上已有的本地条目。
  // static：后台导入线程也要调用（降级条目先落盘再回 UI），内部
  // 只碰文件基元并持本地文件锁，不碰 entries_ 等 UI 线程状态。
  static void AppendLocal(const std::vector<VaultHttpTotp>& extra);

  // 文件读写基元（static + 文件锁，可从后台线程调用）
  std::vector<totp::OtpauthEntry> CollectLocalFromMemory() const;
  // complete 非空时回填「磁盘内容是否被完整读出」：文件不存在/为空
  // 为 true；打不开、DPAPI 解密失败、或任一非空行解析失败为 false。
  // 为 false 时调用方不得全量/合并覆写，否则读不出的条目会被抹掉。
  static std::vector<totp::OtpauthEntry> ReadLocalFile(
      bool* complete = nullptr);
  static void WriteLocalFile(const std::vector<totp::OtpauthEntry>& items,
                             bool allow_empty = false);

  HWND hwnd_ = nullptr;
  bool want_visible_ = false;
  ULONGLONG shown_tick_ = 0;
  bool light_theme_ = true;
  const FenceStylePreset* preset_ = nullptr;
  uint32_t preset_fp_ = 0;  // theme_surface::Fingerprint guard
  bool dragging_ = false;
  bool tracking_leave_ = false;
  POINT drag_offset_{};
  int saved_x_ = 0;
  int saved_y_ = 0;
  bool has_saved_pos_ = false;
  int dpi_ = 96;
  int hover_row_ = -1;
  int keyboard_row_ = -1;  // entry index selected by keyboard, -1 = none
  int hover_delete_row_ = -1;
  int hover_copy_row_ = -1;
  bool hover_add_ = false;
  bool hover_export_ = false;
  // 复制成功的行内反馈：该行复制图标短暂变对勾（不只靠 Toast）。
  int copied_row_ = -1;
  ULONGLONG copied_tick_ = 0;
  int scroll_offset_ = 0;
  int wheel_rem_ = 0;  // sub-notch wheel remainder (high-precision wheels)
  std::wstring search_query_;
  size_t search_caret_ = 0;
  bool search_focused_ = false;
  bool caret_visible_ = true;
  bool loading_remote_ = false;
  // 已登录但主密钥未派生（重启后未解锁）：云端条目只是看不见，
  // 不是丢了。空状态据此提示解锁，而不是误报「还没有绑定」。
  bool cloud_locked_ = false;
  // 云端拉取失败（网络/服务端）：面板只显示本机条目，必须明示
  // 云端条目缺失，避免误以为条目丢了或已同步。
  bool cloud_pull_failed_ = false;
  // 头部状态副行用缓存（Reload/导出时刷新）：Present 每秒+悬停
  // 都跑，不能每帧读会话文件判断登录态。
  bool account_logged_in_ = false;
  bool account_unlocked_ = false;

  std::vector<VaultHttpTotp> entries_;
  // entries_ 的本地部分是否已与磁盘对齐（LoadLocal 成功读盘，或
  // EnsureLocalLoaded 已把磁盘条目并入）。为假时 SaveLocal 拒绝全量覆写。
  bool local_loaded_ = false;
  std::shared_ptr<AsyncLoadState> async_state_ =
      std::make_shared<AsyncLoadState>();
  std::shared_ptr<AsyncAddState> add_state_ =
      std::make_shared<AsyncAddState>();
  bool importing_ = false;
  // 在途导入批次绑定的会话（OnAddDone 校验用）。
  uint64_t import_session_gen_ = 0;
  std::wstring import_account_;
  std::shared_ptr<AsyncExportState> export_state_ =
      std::make_shared<AsyncExportState>();
  bool export_pending_ = false;
  bool exporting_ = false;
  ExportSnapshotFn export_done_;
  std::vector<PendingAdd> pending_adds_;
  AddDoneFn add_done_;

  MovedFn on_moved_;
  HideFn on_hide_;
  ReloadFn on_reload_;
  AddFn on_add_;
  ExportFn on_export_;

  HDC layer_dc_ = nullptr;
  HBITMAP layer_dib_ = nullptr;
  HGDIOBJ layer_old_ = nullptr;
  void* layer_bits_ = nullptr;
  int layer_w_ = 0;
  int layer_h_ = 0;
};
