#pragma once

// WebView2 host hardening (AUDIT3 P1-2):
//  - DevTools uniformly disabled in every host.
//  - Top-level navigation allowlist (own shell pages only), new-window
//    requests handled-and-dropped, permission requests denied by default.
//  - Bridge messages only accepted from shell-page sources, with a length
//    cap, before they reach each host's command dispatcher.
//  - CSP: every asset page carries a <meta> Content-Security-Policy
//    (default-src 'none'; inline scripts pinned by sha256 hash, external
//    scripts/styles only from the local asset origin). Regenerate/verify
//    with scripts/check_webview_csp.py after editing any asset page —
//    an inline-script edit without a hash refresh blocks that script.
//    Host-injected script (ExecuteScript / document-created) is not
//    subject to page CSP, so host pushes keep working.
//  - Hide/show suspension: TrySuspend on hide, Resume on show, shared by
//    the mist/settings/search/notes hosts (state machine in
//    security_guards.h). Host calls into a suspended page resume it
//    first (ResumeForHostCall) so pulls/pushes never stall.

#include "security_guards.h"

#include <memory>

#ifndef interface
#define interface struct
#endif
#include <WebView2.h>
#include <wrl.h>

#include <string>

namespace webguard {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

inline void HardenSettings(ICoreWebView2* web) {
  if (!web) return;
  ComPtr<ICoreWebView2Settings> settings;
  if (SUCCEEDED(web->get_Settings(&settings)) && settings) {
    settings->put_AreDevToolsEnabled(FALSE);
  }
}

// NavigationStarting + NewWindowRequested + PermissionRequested guards.
// `allow_app_desknote` is only for the notes hosts (virtual-host shell).
// Hosts with their own NavigationStarting logic (notes external-drop)
// install the new-window/permission half via InstallWindowAndPermissionGuards
// and apply secguard::IsAllowedWebViewNavigation in their handler.
inline void InstallWindowAndPermissionGuards(ICoreWebView2* web) {
  if (!web) return;
  web->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args)
              -> HRESULT {
            if (args) args->put_Handled(TRUE);  // drop: no popups, ever
            return S_OK;
          })
          .Get(),
      nullptr);
  web->add_PermissionRequested(
      Callback<ICoreWebView2PermissionRequestedEventHandler>(
          [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args)
              -> HRESULT {
            if (args) {
              args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
            }
            return S_OK;
          })
          .Get(),
      nullptr);
}

inline void InstallNavigationGuards(ICoreWebView2* web,
                                    bool allow_app_desknote) {
  if (!web) return;
  web->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [allow_app_desknote](
              ICoreWebView2*,
              ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            if (!args) return S_OK;
            LPWSTR uri_raw = nullptr;
            if (FAILED(args->get_Uri(&uri_raw)) || !uri_raw) {
              args->put_Cancel(TRUE);
              return S_OK;
            }
            const std::wstring uri(uri_raw);
            CoTaskMemFree(uri_raw);
            if (!secguard::IsAllowedWebViewNavigation(uri,
                                                      allow_app_desknote)) {
              args->put_Cancel(TRUE);
            }
            return S_OK;
          })
          .Get(),
      nullptr);
  InstallWindowAndPermissionGuards(web);
}

// True when a WebMessageReceived payload may reach the host dispatcher:
// source is a shell page and the message is within the host's size cap.
inline bool AcceptWebMessage(ICoreWebView2WebMessageReceivedEventArgs* args,
                             bool allow_app_desknote, size_t max_chars,
                             std::wstring* message_out) {
  if (!args || !message_out) return false;
  LPWSTR source_raw = nullptr;
  if (FAILED(args->get_Source(&source_raw)) || !source_raw) return false;
  const std::wstring source(source_raw);
  CoTaskMemFree(source_raw);
  if (!secguard::IsAllowedWebMessageSource(source, allow_app_desknote)) {
    return false;
  }
  LPWSTR raw = nullptr;
  if (FAILED(args->TryGetWebMessageAsString(&raw)) || !raw) return false;
  std::wstring message(raw);
  CoTaskMemFree(raw);
  if (message.size() > max_chars) return false;
  *message_out = std::move(message);
  return true;
}

// ---------------------------------------------------------------------------
// Hide/show suspension (all persistent hosts + mist dialogs)
// ---------------------------------------------------------------------------
//
// The state is shared_ptr-held by the host so the async TrySuspend
// completion can safely outlive the host object; on destroy the host
// calls ResetSuspendState, which marks the old state dead (late
// completions become no-ops) and installs a fresh one for the next
// WebView. Every failure path degrades to the pre-suspension behaviour
// (page keeps running hidden) instead of breaking the window.

inline std::shared_ptr<secguard::WebSuspendState> MakeSuspendState() {
  return std::make_shared<secguard::WebSuspendState>();
}

inline void ResetSuspendState(
    std::shared_ptr<secguard::WebSuspendState>& state) {
  if (state) secguard::SuspendDestroyed(*state);
  state = MakeSuspendState();
}

inline void ResumeWeb(ICoreWebView2* web) {
  if (!web) return;
  ComPtr<ICoreWebView2_3> web3;
  if (SUCCEEDED(web->QueryInterface(IID_PPV_ARGS(&web3))) && web3) {
    web3->Resume();
  }
}

// Hide path: controller invisible first (TrySuspend requires it), then
// suspend a ready page. `page_ready` mirrors each host's ready flag.
inline void SuspendOnHide(
    const std::shared_ptr<secguard::WebSuspendState>& state,
    ICoreWebView2Controller* controller, ICoreWebView2* web,
    bool page_ready) {
  if (controller) controller->put_IsVisible(FALSE);
  if (!state || !web || !secguard::SuspendOnHide(*state, page_ready)) {
    return;
  }
  ComPtr<ICoreWebView2_3> web3;
  if (FAILED(web->QueryInterface(IID_PPV_ARGS(&web3))) || !web3) {
    // No ICoreWebView2_3 (ancient runtime): stay unsuspended.
    secguard::SuspendCompleted(*state, /*success=*/false);
    return;
  }
  // Capture state + web3 by value: both must survive until completion,
  // even if the host is destroyed meanwhile (dead flag then no-ops).
  web3->TrySuspend(
      Callback<ICoreWebView2TrySuspendCompletedHandler>(
          [state, web3](HRESULT hr, BOOL is_successful) -> HRESULT {
            const bool ok = SUCCEEDED(hr) && is_successful != FALSE;
            if (secguard::SuspendCompleted(*state, ok)) {
              web3->Resume();
            }
            return S_OK;
          })
          .Get());
}

// Show path: resume before the host makes the controller visible, so
// the first painted frame is live and JS state/focus/scroll survive.
inline void ResumeOnShow(
    const std::shared_ptr<secguard::WebSuspendState>& state,
    ICoreWebView2* web) {
  if (state && secguard::ResumeOnShow(*state)) ResumeWeb(web);
}

// Host is about to ExecuteScript/PostWebMessage/pull from the page,
// possibly while hidden: resume first or the call stalls until show.
inline void ResumeForHostCall(
    const std::shared_ptr<secguard::WebSuspendState>& state,
    ICoreWebView2* web) {
  if (state && secguard::ResumeForHostCall(*state)) ResumeWeb(web);
}

// Percent-encoded file URL for a local path. The previous string-concat
// form broke (or navigated elsewhere) when the install path contained
// '#', '?', '%' or spaces.
inline std::wstring FileUrlFromPath(const std::wstring& path) {
  std::string utf8;
  if (!path.empty()) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, path.data(),
                                      static_cast<int>(path.size()), nullptr,
                                      0, nullptr, nullptr);
    if (n > 0) {
      utf8.assign(static_cast<size_t>(n), '\0');
      WideCharToMultiByte(CP_UTF8, 0, path.data(),
                          static_cast<int>(path.size()), utf8.data(), n,
                          nullptr, nullptr);
    }
  }
  std::wstring url = L"file:///";
  static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
  for (unsigned char c : utf8) {
    if (c == '\\') c = '/';
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '/' || c == ':' ||
                            c == '-' || c == '_' || c == '.' || c == '~';
    if (unreserved) {
      url.push_back(static_cast<wchar_t>(c));
    } else {
      url.push_back(L'%');
      url.push_back(kHex[c >> 4]);
      url.push_back(kHex[c & 0xF]);
    }
  }
  return url;
}

}  // namespace webguard
