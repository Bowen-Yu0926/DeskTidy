#include "help_center.h"

#include "first_run.h"
#include "app_prefs.h"
#include "i18n.h"
#include "mist_msg.h"
#include "mist_webview.h"
#include "paths_util.h"
#include "tool_paths.h"
#include "tools_misc.h"

#include <Shellapi.h>

#include <fstream>
#include <sstream>
#include <string>

namespace {

std::wstring FindHelpDocHtml() {
  wchar_t mod[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, mod, MAX_PATH);
  std::wstring dir = mod;
  const size_t slash = dir.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    dir.resize(slash);
  }
  const std::wstring candidates[] = {
      JoinPath(dir, L"docs\\desktidy.html"),
      JoinPath(dir, L"..\\docs\\desktidy.html"),
      JoinPath(dir, L"..\\..\\docs\\desktidy.html"),
      JoinPath(ExeDir(), L"docs\\desktidy.html"),
  };
  for (const auto& c : candidates) {
    if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) {
      return c;
    }
  }
  return {};
}

// Read a whole file (UTF-8). Returns empty on failure.
std::string ReadWholeFile(const std::wstring& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// file:// URL (with trailing slash) for a directory, UTF-8 percent-encoded
// so install paths with spaces or non-ASCII characters still resolve.
std::string FileUrlForDir(const std::wstring& dir) {
  const int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
  if (len <= 1) {
    return {};
  }
  std::string utf8(static_cast<size_t>(len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, utf8.data(), len, nullptr,
                      nullptr);
  static const char kHex[] = "0123456789ABCDEF";
  // Extended-length paths (\\?\C:\..., \\?\UNC\server\share\...) are
  // not valid URL material; strip the prefix back to the plain form.
  if (utf8.rfind("\\\\?\\UNC\\", 0) == 0) {
    utf8 = "\\\\" + utf8.substr(8);
  } else if (utf8.rfind("\\\\?\\", 0) == 0) {
    utf8 = utf8.substr(4);
  }
  // UNC dirs (\\server\share\...) keep their leading // as the URL host.
  const bool unc = utf8.size() >= 2 && utf8[0] == '\\' && utf8[1] == '\\';
  std::string url = unc ? "file:" : "file:///";
  for (const unsigned char ch : utf8) {
    const bool keep = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                      (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
                      ch == '_' || ch == '~' || ch == '/' || ch == ':';
    if (ch == '\\') {
      url += '/';
    } else if (keep) {
      url += static_cast<char>(ch);
    } else {
      url += '%';
      url += kHex[ch >> 4];
      url += kHex[ch & 0x0F];
    }
  }
  if (url.empty() || url.back() != '/') {
    url += '/';
  }
  return url;
}

// The injected manual is written to the data directory, where the template's
// relative references (images/*.jpg, desknote.html) do not exist. Point them
// back at the docs directory the template came from. Anchors (#manual-*),
// absolute URLs and data URIs are left untouched.
void RewriteRelativeRefs(std::string& html, const std::string& base_url) {
  if (base_url.empty()) {
    return;
  }
  static const char* kAttrs[] = {"src=\"", "href=\"", "src='", "href='"};
  static const char* kSkipPrefixes[] = {"#", "/", "?"};
  for (const char* attr : kAttrs) {
    const std::string needle = attr;
    size_t pos = 0;
    while ((pos = html.find(needle, pos)) != std::string::npos) {
      const size_t value = pos + needle.size();
      bool skip = value >= html.size() ||
                  html[value] == '"' || html[value] == '\'';
      // Any scheme (http:, HTTPS:, tel:, data:, ...) is already absolute;
      // only scheme-less relative references get the base prepended.
      if (!skip && ((html[value] >= 'A' && html[value] <= 'Z') ||
                    (html[value] >= 'a' && html[value] <= 'z'))) {
        size_t j = value + 1;
        while (j < html.size() &&
               ((html[j] >= 'A' && html[j] <= 'Z') ||
                (html[j] >= 'a' && html[j] <= 'z') ||
                (html[j] >= '0' && html[j] <= '9') || html[j] == '+' ||
                html[j] == '-' || html[j] == '.')) {
          ++j;
        }
        if (j < html.size() && html[j] == ':') {
          skip = true;
        }
      }
      for (const char* prefix : kSkipPrefixes) {
        const std::string p = prefix;
        if (html.compare(value, p.size(), p) == 0) {
          skip = true;
          break;
        }
      }
      if (skip) {
        pos = value;
        continue;
      }
      html.insert(value, base_url);
      pos = value + base_url.size();
    }
  }
}

// Inject the operations handbook chapters (sections, #manual-* anchors,
// search box) into the manual template. The chapters asset is copied next
// to the exe at build time.
void OpenHelpDocs(HWND owner) {
  const std::wstring path = FindHelpDocHtml();
  if (path.empty()) {
    MistAlert(owner, L"无法打开帮助",
              L"未找到帮助页模板（docs/desktidy.html）。请确认安装完整。",
              MistMsgTone::Warn);
    return;
  }
  std::string html = ReadWholeFile(path);
  const std::wstring chapters_path =
      MistFindAssetHtml(L"dialogs\\help_manual_chapters.html");
  if (!chapters_path.empty()) {
    const std::string chapters = ReadWholeFile(chapters_path);
    const std::string open_marker = "<!-- HELP_MANUAL -->";
    const std::string close_marker = "<!-- /HELP_MANUAL -->";
    const size_t open_pos = html.find(open_marker);
    const size_t close_pos = html.find(close_marker);
    if (!chapters.empty() && open_pos != std::string::npos &&
        close_pos != std::string::npos && close_pos > open_pos) {
      html = html.substr(0, open_pos) + chapters +
             html.substr(close_pos + close_marker.size());
    }
  }
  // Template-relative images/links must resolve against docs/, not the
  // data directory the injected file is written to.
  const size_t slash = path.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    RewriteRelativeRefs(html, FileUrlForDir(path.substr(0, slash)));
  }
  const std::wstring out = JoinPath(NativeDataDir(), L"DeskTidy_manual.html");
  {
    std::ofstream f(out, std::ios::binary);
    if (f) {
      f << html;
    }
  }
  ShellExecuteW(owner, L"open", out.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void ReplayFirstRunGuide(HWND owner) {
  const std::wstring marker = JoinPath(NativeDataDir(), L"firstrun.done");
  DeleteFileW(marker.c_str());
  // MaybeShowFirstRun gates on the persisted prefs flag; deleting only the
  // legacy marker made "replay guide" a no-op on every modern profile.
  AppPrefs prefs = LoadAppPrefs();
  if (prefs.first_run_guide_done) {
    prefs.first_run_guide_done = false;
    SaveAppPrefs(prefs);
  }
  MaybeShowFirstRun(owner);
}

}  // namespace

void ShowAppHelpCenter(HWND owner) {
  MistWebDialog dlg;
  dlg.owner = owner;
  dlg.user_data_subdir = L"webview2-help";
  dlg.html_path = MistFindAssetHtml(L"dialogs\\help.html");
  if (dlg.html_path.empty()) {
    MistAlert(owner, L"帮助", L"找不到 help.html", MistMsgTone::Warn);
    return;
  }
  dlg.build_state = []() { return std::wstring(L"{\"type\":\"state\"}"); };
  constexpr WPARAM kDeferOpenDocs = 1;
  constexpr WPARAM kDeferUpdates = 2;
  bool launch_guide = false;
  dlg.on_deferred = [&](WPARAM op, LPARAM) {
    HWND parent = dlg.hwnd ? dlg.hwnd : owner;
    if (op == kDeferOpenDocs) {
      OpenHelpDocs(parent);
    } else if (op == kDeferUpdates) {
      OpenUpdatePage(parent);
    }
  };
  dlg.on_message = [&](const std::wstring& json) -> bool {
    const std::wstring type = MistJsonStringField(json, L"type");
    if (type != L"action") {
      return false;
    }
    const std::wstring id = MistJsonStringField(json, L"id");
    if (id == L"ready") {
      MistWebDialogPushState(&dlg);
      return false;
    }
    if (id == L"open_docs") {
      if (dlg.hwnd) {
        PostMessageW(dlg.hwnd, WM_APP + 81, kDeferOpenDocs, 0);
      }
      return false;
    }
    if (id == L"guide") {
      launch_guide = true;
      MistWebDialogClose(&dlg);
      return true;
    }
    if (id == L"updates") {
      if (dlg.hwnd) {
        PostMessageW(dlg.hwnd, WM_APP + 81, kDeferUpdates, 0);
      }
      return false;
    }
    return id == L"close";
  };
  MistWebDialogRun(&dlg, L"帮助", 680, 620);
  if (launch_guide) {
    ReplayFirstRunGuide(owner);
  }
}
