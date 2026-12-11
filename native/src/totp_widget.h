#pragma once

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct FenceStylePreset;

#include "totp.h"
#include "vault_totp_http.h"

// 桌面验证器悬浮卡片。
//
// 交互模型：
//   - 常驻桌面层的悬浮卡片（与 ClockWidget 同为 WS_POPUP + ULW 分层绘制 + SoftSeatToOwner）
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

  ~TotpWidget() { Destroy(); }

  bool Create(HINSTANCE instance);
  void Destroy();
  void Show();
  void Hide();
  void SetVisible(bool on);
  bool IsVisible() const { return want_visible_; }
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

  // 追加一条（已登录且已解锁时同步云端，否则保存本地）。
  bool AddEntry(const totp::OtpauthEntry& entry,
                const std::vector<BYTE>& master_key);

  // 批量追加。已登录时逐条上传，全部完成后只刷新一次列表
  //（逐条 AddEntry 会变成 N 次 POST + N 次 GET）。
  // 返回成功写入的条数（含降级到本地的）。
  // degraded 非空时写入「云端失败、降级存本地」的条数，供调用方提示用户。
  int AddEntries(const std::vector<totp::OtpauthEntry>& entries,
                 const std::vector<BYTE>& master_key,
                 int* degraded = nullptr);

  // 删除指定下标。
  bool RemoveAt(size_t index);

  // 当前内存中的条目（供设置页展示/导出）。
  const std::vector<VaultHttpTotp>& Entries() const { return entries_; }

  void SetOnMoved(MovedFn fn) { on_moved_ = std::move(fn); }
  void SetOnHideRequested(HideFn fn) { on_hide_ = std::move(fn); }
  void SetOnReloadRequested(ReloadFn fn) { on_reload_ = std::move(fn); }

 private:
  struct AsyncLoadState {
    std::mutex mu;
    bool alive = true;
    uint64_t latest_gen = 0;
    uint64_t completed_gen = 0;
    bool ok = false;
    std::vector<VaultHttpTotp> items;
  };

  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
  void Present();
  bool EnsureLayerBuffer(int w, int h);
  void ReleaseLayerBuffer();
  void Tick();
  void CopyCodeAt(size_t index);
  void ShowContextMenu(POINT screen, int hit_row);
  RECT HostWorkArea() const;
  int S(int px) const;
  int HeaderHeight() const;
  int RowHeight() const;
  int FooterHeight() const;
  int ContentHeight() const;
  void UpdateSizeForContent();
  void ClampScrollOffset();
  int HitTest(POINT client) const;
  void OnRemoteLoaded(uint64_t gen);

  void LoadLocal();
  // 确保磁盘上的本地条目已并入 entries_（云端路径不读本地文件，
  // 冷启动时 entries_ 里可能一条本地条目都没有）。已加载则直接返回。
  void EnsureLocalLoaded();
  // 全量覆盖写：磁盘内容以 entries_ 中的本地条目为准（删除必须用这个）。
  // local_loaded_ 为假时拒绝覆写，防止把磁盘上离线条目清空。
  void SaveLocal();
  // 追加合并写：仅用于云端失败降级，避免覆盖磁盘上已有的本地条目。
  void AppendLocal(const std::vector<VaultHttpTotp>& extra);

  // 文件读写基元
  std::vector<totp::OtpauthEntry> CollectLocalFromMemory() const;
  std::vector<totp::OtpauthEntry> ReadLocalFile() const;
  void WriteLocalFile(const std::vector<totp::OtpauthEntry>& items) const;

  HWND hwnd_ = nullptr;
  bool want_visible_ = false;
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
  int scroll_offset_ = 0;
  bool loading_remote_ = false;

  std::vector<VaultHttpTotp> entries_;
  // entries_ 的本地部分是否已与磁盘对齐（LoadLocal 成功读盘，或
  // EnsureLocalLoaded 已把磁盘条目并入）。为假时 SaveLocal 拒绝全量覆写。
  bool local_loaded_ = false;
  std::shared_ptr<AsyncLoadState> async_state_ =
      std::make_shared<AsyncLoadState>();

  MovedFn on_moved_;
  HideFn on_hide_;
  ReloadFn on_reload_;

  HDC layer_dc_ = nullptr;
  HBITMAP layer_dib_ = nullptr;
  HGDIOBJ layer_old_ = nullptr;
  void* layer_bits_ = nullptr;
  int layer_w_ = 0;
  int layer_h_ = 0;
};
