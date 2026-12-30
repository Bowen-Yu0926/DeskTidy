#include "update_check.h"

#include "i18n.h"
#include "paths_util.h"
#include "update_json.h"
#include "update_release_guard.h"
#include "update_verify.h"

#include <Shellapi.h>
#include <TlHelp32.h>
#include <bcrypt.h>
#include <winhttp.h>

#include "log.h"
#include "toast.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "bcrypt.lib")

namespace {

constexpr wchar_t kHost[] = L"api.github.com";
constexpr wchar_t kPath[] =
    L"/repos/Bowen-Yu0926/DeskTidy/releases/latest";
constexpr wchar_t kReleasesPage[] =
    L"https://github.com/Bowen-Yu0926/DeskTidy/releases/latest";

std::atomic<bool> g_update_shutdown{false};

struct ParsedVersion {
  std::vector<uint64_t> parts;
  bool is_prerelease = false;
};

ParsedVersion ParseVersion(const std::wstring& raw) {
  ParsedVersion out;
  std::wstring t = raw;
  while (!t.empty() && (t.front() == L'v' || t.front() == L'V')) {
    t.erase(t.begin());
  }
  const size_t plus = t.find(L'+');
  if (plus != std::wstring::npos) {
    t.resize(plus);
  }
  const size_t dash = t.find(L'-');
  if (dash != std::wstring::npos) {
    out.is_prerelease = true;
    t.resize(dash);
  }
  size_t i = 0;
  while (i < t.size()) {
    while (i < t.size() && t[i] == L'.') {
      ++i;
    }
    if (i >= t.size()) {
      break;
    }
    uint64_t n = 0;
    bool any = false;
    while (i < t.size() && t[i] >= L'0' && t[i] <= L'9') {
      const uint64_t d = static_cast<uint64_t>(t[i] - L'0');
      if (n <= (UINT64_MAX - d) / 10) {
        n = n * 10 + d;
      } else {
        n = UINT64_MAX;
      }
      any = true;
      ++i;
    }
    if (any) {
      out.parts.push_back(n);
    } else {
      ++i;
    }
  }
  if (out.parts.empty()) {
    out.parts.push_back(0);
  }
  return out;
}

bool IsNewer(const std::wstring& latest, const std::wstring& current) {
  const auto a = ParseVersion(latest);
  const auto b = ParseVersion(current);
  const size_t n = (std::max)(a.parts.size(), b.parts.size());
  for (size_t i = 0; i < n; ++i) {
    const uint64_t av = i < a.parts.size() ? a.parts[i] : 0;
    const uint64_t bv = i < b.parts.size() ? b.parts[i] : 0;
    if (av != bv) {
      return av > bv;
    }
  }
  // SemVer：同主版本号下，正式版高于预发布版（如 4.0.74 > 4.0.74-rc.1）。
  if (!a.is_prerelease && b.is_prerelease) {
    return true;
  }
  return false;
}

std::wstring Widen(const std::string& s) { return WidenUtf8(s); }

std::wstring ToLowerW(const std::wstring& s) {
  std::wstring o = s;
  for (auto& c : o) {
    if (c >= L'A' && c <= L'Z') {
      c = c - L'A' + L'a';
    }
  }
  return o;
}

std::wstring UrlFilename(const std::wstring& url) {
  const size_t slash = url.find_last_of(L'/');
  std::wstring name = (slash == std::wstring::npos) ? url : url.substr(slash + 1);
  const size_t q = name.find_first_of(L"?#");
  if (q != std::wstring::npos) {
    name.resize(q);
  }
  // 拒绝路径遍历或非法路径字符
  if (name.empty() || name == L"." || name == L".." ||
      name.find(L'\\') != std::wstring::npos ||
      name.find(L':') != std::wstring::npos ||
      name.find(L"..") != std::wstring::npos) {
    return {};
  }
  return name;
}

// Whitelist hosts for installer/digest bytes (mirrors Python update_installer).
bool AllowedDownloadHost(const std::wstring& url) {
  URL_COMPONENTS uc{};
  wchar_t host[256] = {};
  uc.dwStructSize = sizeof(uc);
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) ||
      uc.nScheme != INTERNET_SCHEME_HTTPS) {
    return false;
  }
  const std::wstring h = ToLowerW(host);
  const std::wstring suffix = L".githubusercontent.com";
  return h == L"github.com" || h == L"objects.githubusercontent.com" ||
         (h.size() >= suffix.size() &&
          h.compare(h.size() - suffix.size(), suffix.size(), suffix) == 0);
}

// Crack an https URL into connect host/port + WinHttpOpenRequest target.
// AUDIT5 P1: "?query#fragment" lives in URL_COMPONENTS::lpszExtraInfo,
// not lpszUrlPath. Reading only the path dropped the signed query on
// GitHub's 302 target (release-assets...?sp=...&sig=...), so the
// follow-up request would be rejected. JoinRequestTarget reassembles
// path+query and strips the fragment.
bool CrackUrlForRequest(const std::wstring& url, std::wstring* host,
                        INTERNET_PORT* port, std::wstring* target) {
  URL_COMPONENTS uc{};
  wchar_t host_buf[256] = {};
  wchar_t path_buf[4096] = {};
  wchar_t extra_buf[8192] = {};
  uc.dwStructSize = sizeof(uc);
  uc.lpszHostName = host_buf;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path_buf;
  uc.dwUrlPathLength = 4096;
  uc.lpszExtraInfo = extra_buf;
  uc.dwExtraInfoLength = 8192;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) ||
      uc.nScheme != INTERNET_SCHEME_HTTPS) {
    return false;
  }
  *host = std::wstring(host_buf, uc.dwHostNameLength);
  *port = uc.nPort ? uc.nPort : INTERNET_DEFAULT_HTTPS_PORT;
  *target = updguard::JoinRequestTarget(
      std::wstring(path_buf, uc.dwUrlPathLength),
      std::wstring(extra_buf, uc.dwExtraInfoLength));
  return !host->empty();
}

HINTERNET OpenUpdaterHttpSession() {
  // 使用 AUTOMATIC_PROXY 自动遵循 Windows 系统代理（Win10/Win11 原生支持），
  // 避免未开 TUN 模式时绕过系统代理直连 api.github.com 触发公共 IP 403 限流。
  HINTERNET session =
      WinHttpOpen(L"DeskTidyNative-Updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session) {
    session = WinHttpOpen(L"DeskTidyNative-Updater",
                          WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  }
  return session;
}

bool HttpGetJson(std::string* body, std::wstring* err) {
  HINTERNET session = OpenUpdaterHttpSession();
  if (!session) {
    *err = L"WinHttpOpen failed";
    return false;
  }
  WinHttpSetTimeouts(session, 8000, 8000, 8000, 8000);
  HINTERNET conn = WinHttpConnect(session, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
  if (!conn) {
    *err = L"connect failed";
    WinHttpCloseHandle(session);
    return false;
  }
  HINTERNET req =
      WinHttpOpenRequest(conn, L"GET", kPath, nullptr, WINHTTP_NO_REFERER,
                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
  if (!req) {
    *err = L"open request failed";
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return false;
  }
  WinHttpAddRequestHeaders(
      req,
      L"Accept: application/vnd.github+json\r\nUser-Agent: DeskTidyNative-Updater\r\n",
      static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);
  if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                          WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
      !WinHttpReceiveResponse(req, nullptr)) {
    *err = L"request failed";
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return false;
  }
  DWORD status = 0;
  DWORD status_sz = sizeof(status);
  WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz,
                      WINHTTP_NO_HEADER_INDEX);
  std::string out;
  bool read_ok = true;
  constexpr size_t kMaxJsonBytes = 4u * 1024u * 1024u;
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req, &avail)) {
      read_ok = false;
      break;
    }
    if (avail == 0) {
      break;
    }
    if (out.size() + avail > kMaxJsonBytes) {
      read_ok = false;
      break;
    }
    std::string chunk(avail, '\0');
    DWORD read = 0;
    if (!WinHttpReadData(req, chunk.data(), avail, &read)) {
      read_ok = false;
      break;
    }
    chunk.resize(read);
    out += chunk;
  }
  WinHttpCloseHandle(req);
  WinHttpCloseHandle(conn);
  WinHttpCloseHandle(session);
  if (!read_ok) {
    *err = Tr("update_err_info_interrupted");
    return false;
  }
  if (status < 200 || status >= 300) {
    *err = L"HTTP " + std::to_wstring(status);
    return false;
  }
  *body = std::move(out);
  return true;
}

bool QueryRedirectLocation(HINTERNET req, std::wstring* loc);

// 当 api.github.com 触发未认证 IP 60次/小时 403 限流时，改用网页端
// https://github.com/<owner>/<repo>/releases/latest 的 302 重定向解析最新 tag，
// 该路径不受 REST API 频控限制。
bool HttpResolveLatestTagFromWeb(std::wstring* tag, std::wstring* html_url,
                                 std::wstring* err) {
  HINTERNET session = OpenUpdaterHttpSession();
  if (!session) {
    if (err) *err = L"WinHttpOpen failed";
    return false;
  }
  WinHttpSetTimeouts(session, 8000, 8000, 8000, 8000);
  HINTERNET conn =
      WinHttpConnect(session, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
  HINTERNET req =
      conn ? WinHttpOpenRequest(
                 conn, L"HEAD", L"/Bowen-Yu0926/DeskTidy/releases/latest",
                 nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                 WINHTTP_FLAG_SECURE)
           : nullptr;
  if (!req) {
    if (err) *err = L"open request failed";
    if (conn) WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return false;
  }
  DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy,
                   sizeof(policy));
  WinHttpAddRequestHeaders(
      req, L"User-Agent: DeskTidyNative-Updater\r\n", static_cast<DWORD>(-1),
      WINHTTP_ADDREQ_FLAG_ADD);
  if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                          WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
      !WinHttpReceiveResponse(req, nullptr)) {
    if (err) *err = L"request failed";
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return false;
  }
  DWORD status = 0;
  DWORD status_sz = sizeof(status);
  WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz,
                      WINHTTP_NO_HEADER_INDEX);
  std::wstring loc;
  const bool has_loc =
      (status == 301 || status == 302 || status == 303 || status == 307 ||
       status == 308) &&
      QueryRedirectLocation(req, &loc);
  WinHttpCloseHandle(req);
  WinHttpCloseHandle(conn);
  WinHttpCloseHandle(session);
  if (!has_loc) {
    if (err) *err = L"HTTP " + std::to_wstring(status);
    return false;
  }
  const std::wstring marker = L"/releases/tag/";
  const size_t pos = loc.find(marker);
  if (pos == std::wstring::npos) {
    if (err) *err = Tr("update_err_no_release_redirect");
    return false;
  }
  std::wstring t = loc.substr(pos + marker.size());
  const size_t cut = t.find_first_of(L"?#/");
  if (cut != std::wstring::npos) {
    t.resize(cut);
  }
  if (t.empty()) {
    if (err) *err = Tr("update_err_empty_tag");
    return false;
  }
  if (tag) *tag = t;
  if (html_url) {
    if (loc.rfind(L"https://", 0) == 0 && AllowedDownloadHost(loc)) {
      *html_url = loc;
    } else {
      *html_url = L"https://github.com/Bowen-Yu0926/DeskTidy/releases/tag/" + t;
    }
  }
  return true;
}

bool QueryRedirectLocation(HINTERNET req, std::wstring* loc) {
  DWORD len = 0;
  if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION,
                           WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &len,
                           WINHTTP_NO_HEADER_INDEX) &&
      GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0) {
    std::wstring buf(len / sizeof(wchar_t) + 1, L'\0');
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION,
                            WINHTTP_HEADER_NAME_BY_INDEX, buf.data(), &len,
                            WINHTTP_NO_HEADER_INDEX)) {
      buf.resize(len / sizeof(wchar_t));
      while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
      }
      *loc = std::move(buf);
      return !loc->empty();
    }
  }
  return false;
}

// Generic HTTPS GET (text) restricted to the allow-list — used for digest files.
bool HttpGetTextUrl(const std::wstring& url, std::string* body,
                    std::wstring* err) {
  HINTERNET session = OpenUpdaterHttpSession();
  if (!session) {
    *err = L"WinHttpOpen failed";
    return false;
  }
  WinHttpSetTimeouts(session, 8000, 8000, 8000, 8000);
  std::wstring cur_url = url;
  for (int hop = 0; hop < 6; ++hop) {
    if (!AllowedDownloadHost(cur_url)) {
      *err = Tr("update_err_host_not_allowed");
      WinHttpCloseHandle(session);
      return false;
    }
    std::wstring host;
    std::wstring target;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    if (!CrackUrlForRequest(cur_url, &host, &port, &target)) {
      *err = Tr("update_err_bad_url");
      WinHttpCloseHandle(session);
      return false;
    }
    HINTERNET conn = WinHttpConnect(session, host.c_str(), port, 0);
    HINTERNET req = conn ? WinHttpOpenRequest(
                               conn, L"GET", target.c_str(), nullptr,
                               WINHTTP_NO_REFERER,
                               WINHTTP_DEFAULT_ACCEPT_TYPES,
                               WINHTTP_FLAG_SECURE)
                         : nullptr;
    if (!req) {
      *err = L"open request failed";
      if (conn) WinHttpCloseHandle(conn);
      WinHttpCloseHandle(session);
      return false;
    }
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy,
                     sizeof(policy));
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
      *err = L"request failed";
      WinHttpCloseHandle(req);
      WinHttpCloseHandle(conn);
      WinHttpCloseHandle(session);
      return false;
    }
    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    WinHttpQueryHeaders(req,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz,
                        WINHTTP_NO_HEADER_INDEX);
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      std::wstring next_url;
      const bool has_loc = QueryRedirectLocation(req, &next_url);
      WinHttpCloseHandle(req);
      WinHttpCloseHandle(conn);
      if (!has_loc) {
        *err = Tr("update_err_redirect_no_location");
        WinHttpCloseHandle(session);
        return false;
      }
      cur_url = std::move(next_url);
      continue;
    }
    std::string out;
    bool read_ok = true;
    constexpr size_t kMaxTextBytes = 4u * 1024u * 1024u;
    for (;;) {
      DWORD avail = 0;
      if (!WinHttpQueryDataAvailable(req, &avail)) {
        read_ok = false;
        break;
      }
      if (avail == 0) {
        break;
      }
      if (out.size() + avail > kMaxTextBytes) {
        read_ok = false;
        break;
      }
      std::string chunk(avail, '\0');
      DWORD read = 0;
      if (!WinHttpReadData(req, chunk.data(), avail, &read)) {
        read_ok = false;
        break;
      }
      chunk.resize(read);
      out += chunk;
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    if (!read_ok) {
      *err = Tr("update_err_checksum_interrupted");
      return false;
    }
    if (status < 200 || status >= 300) {
      *err = L"HTTP " + std::to_wstring(status);
      return false;
    }
    *body = std::move(out);
    return true;
  }
  WinHttpCloseHandle(session);
  *err = Tr("update_err_too_many_redirects");
  return false;
}

std::string FindHex64(const std::string& text) {
  size_t i = 0;
  while (i < text.size()) {
    if (isxdigit(static_cast<unsigned char>(text[i]))) {
      size_t j = i;
      while (j < text.size() && isxdigit(static_cast<unsigned char>(text[j]))) {
        ++j;
      }
      if (j - i == 64) {
        return text.substr(i, 64);
      }
      i = j;
    } else {
      ++i;
    }
  }
  return {};
}

std::string FindSha256InText(const std::string& text,
                             const std::string& asset_name) {
  // Prefer a hash on the same line as the asset name: sha256sum-style notes
  // put "<hash>  <file>", so scanning forward from the name picked up the
  // *next* asset's digest and made every download fail verification.
  if (!asset_name.empty()) {
    size_t p = 0;
    while ((p = text.find(asset_name, p)) != std::string::npos) {
      size_t line_begin = text.rfind('\n', p);
      line_begin = (line_begin == std::string::npos) ? 0 : line_begin + 1;
      size_t line_end = text.find('\n', p + asset_name.size());
      if (line_end == std::string::npos) {
        line_end = text.size();
      }
      const std::string tok =
          FindHex64(text.substr(line_begin, line_end - line_begin));
      if (!tok.empty()) {
        return tok;
      }
      p += asset_name.size();
    }
  }
  // No per-line match: 仅当正文总共只出现 1 个 64 位十六进制哈希时才返回
  std::string only;
  size_t total_hex64 = 0;
  size_t i = 0;
  while (i < text.size()) {
    if (isxdigit(static_cast<unsigned char>(text[i]))) {
      size_t j = i;
      while (j < text.size() && isxdigit(static_cast<unsigned char>(text[j]))) {
        ++j;
      }
      if (j - i == 64) {
        if (++total_hex64 == 1) {
          only = text.substr(i, 64);
        } else {
          return {};
        }
      }
      i = j;
    } else {
      ++i;
    }
  }
  return total_hex64 == 1 ? only : std::string{};
}

// sha256 for an asset: release body near the name, then a sidecar digest file.
std::string FindChecksum(const std::string& json, const std::string& asset_name) {
  const std::string body = JsonStringField(json, "body");
  std::string tok = FindSha256InText(body, asset_name);
  if (!tok.empty()) {
    return tok;
  }
  const std::wstring sidecars[] = {
      Widen(asset_name) + L".sha256", Widen(asset_name) + L".sha256sum",
      Widen(asset_name) + L".sha256.txt"};
  std::string found;
  ForEachArrayObject(json, "assets", [&](const std::string& obj) {
    if (!found.empty()) {
      return;
    }
    const std::string nm = JsonStringField(obj, "name");
    if (nm.empty()) {
      return;
    }
    bool match = false;
    for (const auto& s : sidecars) {
      if (ToLowerW(Widen(nm)) == ToLowerW(s)) {
        match = true;
        break;
      }
    }
    if (!match) {
      return;
    }
    const std::string ur = JsonStringField(obj, "browser_download_url");
    if (ur.empty()) {
      return;
    }
    std::string txt;
    std::wstring err;
    if (HttpGetTextUrl(Widen(ur), &txt, &err)) {
      const std::string tok = FindHex64(txt);
      if (!tok.empty()) {
        found = tok;
      }
    } else {
      LogLine(L"[update] sidecar digest fetch failed: %s", err.c_str());
    }
  });
  return found;
}

// Chunked streaming download to dir (atomic .part rename) with progress posts.
bool DownloadAsset(const std::wstring& url, const std::wstring& dir,
                   HWND progress_hwnd, std::wstring* err,
                   std::wstring* out_path, long long* out_bytes) {
  std::wstring fname = UrlFilename(url);
  if (fname.empty()) {
    fname = L"DeskTidy_Setup_download.exe";
  }
  const std::wstring final_path = JoinPath(dir, fname);
  const std::wstring tmp_path = final_path + L".part";
  HINTERNET session = OpenUpdaterHttpSession();
  if (!session) {
    *err = L"WinHttpOpen failed";
    return false;
  }
  WinHttpSetTimeouts(session, 8000, 8000, 120000, 120000);
  HINTERNET conn = nullptr;
  HINTERNET req = nullptr;
  std::wstring cur_url = url;
  bool connected = false;
  for (int hop = 0; hop < 6; ++hop) {
    if (!AllowedDownloadHost(cur_url)) {
      *err = Tr("update_err_host_not_allowed");
      WinHttpCloseHandle(session);
      return false;
    }
    std::wstring host;
    std::wstring target;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    if (!CrackUrlForRequest(cur_url, &host, &port, &target)) {
      *err = Tr("update_err_bad_download_url");
      WinHttpCloseHandle(session);
      return false;
    }
    conn = WinHttpConnect(session, host.c_str(), port, 0);
    req = conn ? WinHttpOpenRequest(conn, L"GET", target.c_str(), nullptr,
                                    WINHTTP_NO_REFERER,
                                    WINHTTP_DEFAULT_ACCEPT_TYPES,
                                    WINHTTP_FLAG_SECURE)
               : nullptr;
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (req) {
      WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy,
                       sizeof(policy));
    }
    if (!req || !WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
      *err = Tr("update_err_download_failed");
      if (req) WinHttpCloseHandle(req);
      if (conn) WinHttpCloseHandle(conn);
      WinHttpCloseHandle(session);
      return false;
    }
    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    WinHttpQueryHeaders(req,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz,
                        WINHTTP_NO_HEADER_INDEX);
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      std::wstring next_url;
      const bool has_loc = QueryRedirectLocation(req, &next_url);
      WinHttpCloseHandle(req);
      WinHttpCloseHandle(conn);
      req = nullptr;
      conn = nullptr;
      if (!has_loc) {
        *err = Tr("update_err_redirect_no_location");
        WinHttpCloseHandle(session);
        return false;
      }
      cur_url = std::move(next_url);
      continue;
    }
    if (status < 200 || status >= 300) {
      *err = L"HTTP " + std::to_wstring(status);
      WinHttpCloseHandle(req);
      WinHttpCloseHandle(conn);
      WinHttpCloseHandle(session);
      return false;
    }
    connected = true;
    break;
  }
  if (!connected) {
    *err = Tr("update_err_too_many_redirects");
    WinHttpCloseHandle(session);
    return false;
  }
  long long content_len = 0;
  {
    wchar_t cl_buf[64] = {};
    DWORD cl_sz = sizeof(cl_buf);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                            WINHTTP_HEADER_NAME_BY_INDEX, cl_buf, &cl_sz,
                            WINHTTP_NO_HEADER_INDEX)) {
      content_len = _wcstoi64(cl_buf, nullptr, 10);
      if (content_len < 0) content_len = 0;
    }
  }
  constexpr long long kMaxInstallerDownloadBytes = 512LL * 1024LL * 1024LL;
  if (content_len > kMaxInstallerDownloadBytes) {
    *err = Tr("update_installer_too_large");
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return false;
  }
  HANDLE tmp_h = CreateFileW(
      tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (tmp_h == INVALID_HANDLE_VALUE) {
    *err = Tr("update_err_write_installer");
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return false;
  }
  // 收紧下载临时包 DACL（仅当前用户可读可写），避免便携共享目录被本地其他用户篡改。
  RestrictFileToCurrentUser(tmp_path);
  long long done = 0;
  int last_milestone = -1;
  bool ok = true;
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req, &avail)) {
      ok = false;
      break;
    }
    if (avail == 0) {
      break;
    }
    if (done + static_cast<long long>(avail) > kMaxInstallerDownloadBytes) {
      ok = false;
      break;
    }
    std::string chunk(avail, '\0');
    DWORD read = 0;
    if (!WinHttpReadData(req, chunk.data(), avail, &read) || read == 0) {
      ok = false;
      break;
    }
    DWORD written = 0;
    if (!WriteFile(tmp_h, chunk.data(), read, &written, nullptr) ||
        written != read) {
      ok = false;
      break;
    }
    done += read;
    if (content_len > 0 && progress_hwnd) {
      const int pct = static_cast<int>(done * 100 / content_len);
      // Every 5% (smoother than 10%) without flooding the UI thread.
      const int milestone = pct - (pct % 5);
      if (milestone != last_milestone) {
        last_milestone = milestone;
        PostMessageW(progress_hwnd, kMsgUpdateProgress,
                     static_cast<WPARAM>(pct), 0);
      }
    }
  }
  if (ok) {
    FlushFileBuffers(tmp_h);
  }
  CloseHandle(tmp_h);
  if (done <= 0 || (content_len > 0 && done != content_len)) {
    ok = false;
  }
  WinHttpCloseHandle(req);
  WinHttpCloseHandle(conn);
  WinHttpCloseHandle(session);
  if (!ok) {
    DeleteFileW(tmp_path.c_str());
    *err = Tr("update_err_download_interrupted");
    return false;
  }
  if (!MoveFileExW(tmp_path.c_str(), final_path.c_str(),
                   MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp_path.c_str());
    *err = Tr("update_err_save_installer");
    return false;
  }
  if (progress_hwnd) {
    PostMessageW(progress_hwnd, kMsgUpdateProgress, 100, 0);
  }
  if (out_path) {
    *out_path = final_path;
  }
  if (out_bytes) {
    *out_bytes = done;
  }
  return true;
}

bool ComputeSha256HexFromHandle(HANDLE file_h, std::string* hex) {
  if (file_h == INVALID_HANDLE_VALUE || !hex) {
    return false;
  }
  LARGE_INTEGER zero{};
  if (!SetFilePointerEx(file_h, zero, nullptr, FILE_BEGIN)) {
    return false;
  }
  BCRYPT_ALG_HANDLE alg = nullptr;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) !=
      0) {
    return false;
  }
  BCRYPT_HASH_HANDLE h = nullptr;
  if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) != 0) {
    BCryptCloseAlgorithmProvider(alg, 0);
    return false;
  }
  char buf[65536];
  bool hash_ok = true;
  for (;;) {
    DWORD got = 0;
    if (!ReadFile(file_h, buf, sizeof(buf), &got, nullptr)) {
      hash_ok = false;
      break;
    }
    if (got == 0) {
      break;
    }
    if (BCryptHashData(h, reinterpret_cast<PUCHAR>(buf), got, 0) != 0) {
      hash_ok = false;
      break;
    }
  }
  BYTE digest[32] = {};
  if (hash_ok && BCryptFinishHash(h, digest, 32, 0) != 0) {
    hash_ok = false;
  }
  BCryptDestroyHash(h);
  BCryptCloseAlgorithmProvider(alg, 0);
  if (!hash_ok) {
    return false;
  }
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (int i = 0; i < 32; ++i) {
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 15]);
  }
  *hex = out;
  return true;
}

bool ComputeSha256Hex(const std::wstring& path, std::string* hex) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  BY_HANDLE_FILE_INFORMATION bhfi{};
  const bool valid =
      GetFileInformationByHandle(h, &bhfi) &&
      (bhfi.dwFileAttributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
  const bool ok = valid && ComputeSha256HexFromHandle(h, hex);
  CloseHandle(h);
  return ok;
}

ULONGLONG NowFileTime() {
  FILETIME ft{};
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER u{};
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return u.QuadPart;
}

bool LoadUpdateCache(std::wstring* latest, std::wstring* html, bool* fresh) {
  *fresh = false;
  std::ifstream in(JoinPath(NativeDataDir(), L"update_check_cache.json"));
  if (!in) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string json = ss.str();
  const std::string tag = JsonStringField(json, "tag");
  const std::string url = JsonStringField(json, "html");
  if (tag.empty()) {
    return false;
  }
  *latest = Widen(tag);
  *html = Widen(url);
  const auto p = json.find("\"ticks\"");
  if (p != std::string::npos) {
    const auto c = json.find(':', p);
    if (c != std::string::npos) {
      const unsigned long long ticks =
          std::strtoull(json.c_str() + c + 1, nullptr, 10);
      const unsigned long long ttl = 6ULL * 3600ULL * 10000000ULL;
      const unsigned long long now = NowFileTime();
      *fresh = (now >= ticks) && ((now - ticks) < ttl);
    }
  }
  return true;
}

void SaveUpdateCache(const std::wstring& latest, const std::wstring& html) {
  std::ostringstream out;
  out << "{\n  \"ticks\": " << NowFileTime() << ",\n  \"tag\": \""
      << ::EscapeJsonUtf8(NarrowUtf8(latest)) << "\",\n  \"html\": \""
      << ::EscapeJsonUtf8(NarrowUtf8(html)) << "\"\n}\n";
  AtomicWriteUtf8File(JoinPath(NativeDataDir(), L"update_check_cache.json"),
                      out.str(), false);
}

}  // namespace


std::wstring NativeProductVersion() {
  wchar_t path[MAX_PATH] = {};
  if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) {
    return L"0.0.0";
  }
  DWORD handle = 0;
  const DWORD size = GetFileVersionInfoSizeW(path, &handle);
  if (!size) {
    return L"5.0.13";
  }
  std::vector<BYTE> buf(size);
  if (!GetFileVersionInfoW(path, 0, size, buf.data())) {
    return L"5.0.13";
  }
  VS_FIXEDFILEINFO* fi = nullptr;
  UINT len = 0;
  if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) ||
      !fi) {
    return L"5.0.13";
  }
  wchar_t ver[64];
  swprintf_s(ver, L"%u.%u.%u", HIWORD(fi->dwFileVersionMS),
             LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS));
  return ver;
}

std::wstring NativeDisplayVersion() {
  std::wstring v = NativeProductVersion();
  if (IsDevRuntime()) {
    v += L"-dev";
  }
  return v;
}

// The App message window whose WndProc handles kMsgUpdate*. Set once at
// startup; guarded because startup and UI-thread checks both read it.
std::atomic<HWND> g_update_result_window{nullptr};

void SetUpdateResultWindow(HWND hwnd) {
  g_update_result_window.store(hwnd);
}

HWND UpdateResultWindow(HWND fallback) {
  HWND h = g_update_result_window.load();
  if (h && IsWindow(h)) {
    return h;
  }
  return fallback;
}

void StartUpdateCheckAsync(HWND owner, bool force, bool interactive) {
  static std::atomic<bool> g_checking{false};
  if (g_checking.exchange(true)) {
    LogLine(L"[update] check already in progress, ignoring duplicate request");
    return;
  }
  std::thread([owner, force, interactive]() {
    struct ResetGuard {
      ~ResetGuard() { g_checking.store(false); }
    } reset_guard;
    auto* r = new UpdateCheckResult;
    r->interactive = interactive;
    r->current = NativeProductVersion();
    bool fresh = false;
    if (!force && LoadUpdateCache(&r->latest, &r->html_url, &fresh) && fresh &&
        !r->latest.empty()) {
      LogLine(L"[update] served cached result tag=%s", r->latest.c_str());
    } else {
      std::string body;
      std::wstring err;
      if (HttpGetJson(&body, &err)) {
        r->latest = Widen(JsonStringField(body, "tag_name"));
        r->html_url = Widen(JsonStringField(body, "html_url"));
        if (!r->latest.empty()) {
          SaveUpdateCache(r->latest, r->html_url);
        }
      } else {
        std::wstring web_err;
        if (HttpResolveLatestTagFromWeb(&r->latest, &r->html_url, &web_err)) {
          LogLine(L"[update] api failed (%s), resolved latest via web redirect: %s",
                  err.c_str(), r->latest.c_str());
          SaveUpdateCache(r->latest, r->html_url);
        } else {
          r->error = err;
        }
      }
    }
    if (r->latest.empty() || r->current.empty()) {
      r->status = 0;
      if (r->error.empty()) {
        r->error = Tr("update_err_parse_latest");
      }
    } else if (IsNewer(r->latest, r->current)) {
      r->status = 2;
    } else {
      r->status = 1;
    }
    if (g_update_shutdown.load(std::memory_order_acquire)) {
      delete r;
      return;
    }
    if (!PostMessageW(owner, kMsgUpdateCheckDone, 0, reinterpret_cast<LPARAM>(r))) {
      delete r;
    }
  }).detach();
}

void StartUpdateInstallAsync(HWND owner,
                             const std::wstring& expected_latest) {
  static std::atomic<bool> g_installing{false};
  if (g_installing.exchange(true)) {
    LogLine(L"[update] install already in progress, ignoring duplicate request");
    return;
  }
  std::thread([owner, expected_latest]() {
    struct ResetGuard {
      std::atomic<bool>* flag;
      ~ResetGuard() { flag->store(false); }
    } reset_guard{&g_installing};
    auto* r = new UpdateInstallResult;
    std::string body;
    std::wstring err;
    std::wstring web_tag;
    bool used_web_fallback = false;
    if (!HttpGetJson(&body, &err)) {
      std::wstring web_err;
      if (HttpResolveLatestTagFromWeb(&web_tag, nullptr, &web_err)) {
        used_web_fallback = true;
        LogLine(L"[update] install api failed (%s), using web release tag: %s",
                err.c_str(), web_tag.c_str());
      }
    }
    if (body.empty() && !used_web_fallback) {
      r->error = TrFmt("update_err_fetch_info", err);
    } else {
      std::string asset_name;
      std::wstring asset_url;
      long long asset_size = 0;
      bool have_asset = false;
      // Bind the whole install to one release (AUDIT5 P1): the tag the
      // user confirmed must still be the latest tag, and only that
      // tag's exact installer asset may be downloaded — never the
      // largest Setup exe in the release (intermediate-version replay).
      const std::wstring latest_tag =
          used_web_fallback ? web_tag
                            : Widen(JsonStringField(body, "tag_name"));
      r->version = updguard::NormalizeTagVersion(latest_tag);
      const bool version_changed =
          !expected_latest.empty() &&
          !updguard::SameReleaseVersion(expected_latest, latest_tag);
      if (version_changed) {
        r->error = TrFmt("update_version_changed",
                         updguard::NormalizeTagVersion(expected_latest),
                         r->version);
        LogLine(L"[update] confirmed tag '%s' != latest '%s' — refuse",
                expected_latest.c_str(), latest_tag.c_str());
      } else if (!used_web_fallback) {
        have_asset = FindExeAssetForTag(body, NarrowUtf8(latest_tag),
                                        &asset_name, &asset_url,
                                        &asset_size);
      } else if (!r->version.empty()) {
        const std::wstring wname =
            updguard::InstallerAssetNameForTag(latest_tag);
        asset_name = NarrowUtf8(wname);
        asset_url = L"https://github.com/Bowen-Yu0926/DeskTidy/releases/download/" +
                    latest_tag + L"/" + wname;
        have_asset = true;
      }
      if (version_changed) {
        // Error already set above; do not download anything.
      } else if (!have_asset) {
        r->error = TrFmt(
            "update_asset_missing_for_tag", r->version,
            updguard::InstallerAssetNameForTag(latest_tag));
      } else {
        std::string checksum;
        if (!used_web_fallback) {
          checksum = FindChecksum(body, asset_name);
        } else {
          static const wchar_t* kSidecarExts[] = {L".sha256", L".sha256sum",
                                                  L".sha256.txt"};
          for (const wchar_t* ext : kSidecarExts) {
            std::string sha_text;
            std::wstring sha_err;
            if (HttpGetTextUrl(asset_url + ext, &sha_text, &sha_err)) {
              checksum = FindSha256InText(sha_text, asset_name);
              if (!checksum.empty()) {
                break;
              }
            }
          }
        }
        // 缺少校验值时在清空缓存/下载几十 MB 安装包之前直接中止，避免白耗流量与时间。
        if (checksum.empty()) {
          r->verify_ok = false;
          r->has_checksum = false;
          r->error = Tr("update_err_no_sha256");
          LogLine(L"[update] no digest before download — refuse install");
        } else {
          const std::wstring dir = JoinPath(NativeDataDir(), L"updates");
          CreateDirectoryW(dir.c_str(), nullptr);
          // P2-7: purge stale packages before a new download.
          {
            WIN32_FIND_DATAW fd{};
            const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
              do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                  continue;
                }
                DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
              } while (FindNextFileW(h, &fd));
              FindClose(h);
            }
          }
          std::wstring dest;
          long long bytes = 0;
          if (!DownloadAsset(asset_url, dir, owner, &err, &dest, &bytes)) {
            r->error = TrFmt("update_err_download_detail", err);
            if (!dest.empty()) {
              DeleteFileW(dest.c_str());
            }
          } else {
            r->path = dest;
            r->bytes = bytes;
            r->has_checksum = true;
            std::string hex;
            const bool size_ok = asset_size <= 0 || bytes == asset_size;
            if (!size_ok) {
              r->error = Tr("update_size_mismatch");
              LogLine(L"[update] downloaded %lld bytes, asset size %lld "
                      L"— refuse",
                      bytes, asset_size);
            }
            r->verify_ok = size_ok && ComputeSha256Hex(dest, &hex) &&
                           ToLowerW(Widen(hex)) == ToLowerW(Widen(checksum));
            LogLine(L"[update] sha256 verify %s",
                    r->verify_ok ? L"ok" : L"FAIL");

            // Signature check: the digest and the exe come from the same
            // release, so a compromised release can swap both. Only the
            // Ed25519 manifest (signed with the key compiled into this build)
            // proves the installer is ours. Required once a key is embedded.
            if (r->verify_ok) {
              std::wstring manifest_url;
              std::wstring sig_url;
              const std::string man_name = asset_name + ".manifest";
              const std::string sig_name = asset_name + ".sig";
              std::string manifest, sig_b64;
              std::wstring serr;
              bool sig_ok = false;
              bool sig_skipped = false;
              // Check whether this build even has a key BEFORE demanding the
              // signature assets. The rollout window ships with an empty key;
              // rejecting for a "missing manifest" the client never asked for
              // would block every update until the key is embedded.
              const bool have_sig_urls =
                  used_web_fallback
                      ? ((manifest_url = asset_url + L".manifest",
                          sig_url = asset_url + L".sig", true))
                      : (FindAssetByName(body, man_name, &manifest_url) &&
                         FindAssetByName(body, sig_name, &sig_url));
              if (!BuiltinUpdateKey().configured) {
                sig_ok = true;  // digest-only — see VerifyManifestWithBuiltinKey
                LogLine(L"[update] builtin signing key not configured — "
                        L"signature check SKIPPED (digest only)");
              } else if (!have_sig_urls) {
                sig_ok = false;
                r->error = Tr("update_err_no_signature");
                LogLine(L"[update] manifest/sig asset missing — refuse");
              } else if (!HttpGetTextUrl(manifest_url, &manifest, &serr) ||
                         !HttpGetTextUrl(sig_url, &sig_b64, &serr)) {
                sig_ok = false;
                r->error = TrFmt("update_err_fetch_signature", serr);
                LogLine(L"[update] manifest fetch failed: %s", serr.c_str());
              } else {
                // Trim trailing CR/LF the .sig file may carry.
                while (!sig_b64.empty() && (sig_b64.back() == '\n' ||
                                            sig_b64.back() == '\r' ||
                                            sig_b64.back() == ' ')) {
                  sig_b64.pop_back();
                }
                sig_ok = VerifyManifestWithBuiltinKey(manifest, sig_b64,
                                                      &sig_skipped);
                if (sig_skipped) {
                  LogLine(L"[update] builtin signing key not configured — "
                          L"signature check SKIPPED (digest only)");
                } else {
                  LogLine(L"[update] manifest signature %s",
                          sig_ok ? L"ok" : L"FAIL");
                  if (!sig_ok) {
                    r->error = Tr("update_err_signature_invalid");
                  }
                }
                // Bind the signature to the FILE we actually downloaded.
                //
                // Verifying the Ed25519 signature only proves "this manifest
                // text was authored by the key holder". It says nothing about
                // which installer that manifest describes. The digest checked
                // above (FindChecksum) comes from the same release as the exe —
                // a compromised release can swap exe + .sha256 together and
                // still pass. The signed manifest carries exe_sha256 precisely
                // to close that gap: require it to equal the hash we computed
                // over the downloaded bytes. Without this the signature is
                // decorative — a key holder could sign a manifest for a
                // malicious hash and ship a different exe.
                if (sig_ok) {
                  // Compare the signed manifest's exe_sha256 with the digest
                  // computed over the downloaded bytes (`hex`, lowercase). Both
                  // are std::string; normalise case so an uppercase manifest
                  // value still matches.
                  std::string signed_hex = JsonStringField(manifest, "exe_sha256");
                  for (auto& c : signed_hex) {
                    if (c >= 'A' && c <= 'F') {
                      c = static_cast<char>(c - 'A' + 'a');
                    }
                  }
                  if (signed_hex.empty()) {
                    sig_ok = false;
                    r->error = Tr("update_err_manifest_no_hash");
                    LogLine(L"[update] signed manifest has no exe_sha256 — "
                            L"refuse (cannot bind signature to file)");
                  } else if (signed_hex != hex) {
                    sig_ok = false;
                    r->error =
                        Tr("update_err_hash_mismatch");
                    LogLine(L"[update] manifest exe_sha256 != downloaded "
                            L"digest — refuse (signature/file mismatch)");
                  } else {
                    // 防降级重放（AUDIT5 P1）：签名清单 version 必须
                    // 严格高于当前版本，且必须等于本次 latest tag、
                    // asset 必须存在且等于实际下载的精确文件名。
                    // 只比「高于当前版」会放行中间版本重放。
                    const std::string signed_ver =
                        JsonStringField(manifest, "version");
                    const std::string signed_asset =
                        JsonStringField(manifest, "asset");
                    const std::string signed_schema =
                        JsonNumberField(manifest, "schema");
                    const std::string signed_size =
                        JsonNumberField(manifest, "exe_size");
                    if (signed_ver.empty() ||
                        !IsNewer(Widen(signed_ver), NativeProductVersion())) {
                      sig_ok = false;
                      r->error = Tr("update_err_downgrade");
                      LogLine(L"[update] signed manifest version '%ls' <= current '%ls' — refuse rollback",
                              Widen(signed_ver).c_str(),
                              NativeProductVersion().c_str());
                    } else if (!updguard::SignedManifestBindsToRelease(
                                   signed_ver, signed_asset,
                                   NarrowUtf8(latest_tag), asset_name)) {
                      sig_ok = false;
                      r->error = TrFmt("update_signed_version_mismatch",
                                       r->version);
                      LogLine(L"[update] signed manifest ver='%ls' "
                              L"asset='%ls' does not bind to latest "
                              L"'%s' asset '%ls' — refuse replay",
                              Widen(signed_ver).c_str(),
                              Widen(signed_asset).c_str(),
                              latest_tag.c_str(),
                              Widen(asset_name).c_str());
                    } else if ((!signed_schema.empty() &&
                                signed_schema != "1") ||
                               (!signed_size.empty() &&
                                std::atoll(signed_size.c_str()) != bytes)) {
                      sig_ok = false;
                      r->error = TrFmt("update_signed_version_mismatch",
                                       r->version);
                      LogLine(L"[update] signed manifest schema/size "
                              L"mismatch — refuse");
                    }
                  }
                }
              }
              if (!sig_ok) {
                r->verify_ok = false;
              }
            }

            if (!r->verify_ok) {
              DeleteFileW(dest.c_str());
              r->path.clear();
              if (r->error.empty()) {
                r->error = Tr("update_err_sha256_failed");
              }
            } else {
              r->expected_sha256 = hex;
            }
          }
          (void)asset_size;
        }
      }
    }
    if (r->verify_ok && r->error.empty()) {
      r->ok = true;
    }
    // 不在此处手动清 g_installing，由函数退出时的 ResetGuard RAII 唯一释放，
    // 消除提前释放导致的并发重入清空 updates 目录竞态。
    if (g_update_shutdown.load(std::memory_order_acquire) ||
        !PostMessageW(owner, kMsgUpdateInstallDone, 0,
                      reinterpret_cast<LPARAM>(r))) {
      delete r;
    }
  }).detach();
}

namespace {
// Which sibling processes (DeskNote / deskTerm) are currently running?
// The installer's CloseApplications will ask them to close; DeskNote
// may hold an unsaved note and deskTerm live SSH sessions, so the
// user must hear that explicitly before the silent install starts
// (AUDIT7 F3). Detection is a plain process snapshot — no IPC into
// the siblings (that would need app-side plumbing).
std::wstring RunningSiblings() {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) {
    return {};
  }
  bool note = false;
  bool term = false;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (_wcsicmp(pe.szExeFile, L"deskNote.exe") == 0) {
        note = true;
      } else if (_wcsicmp(pe.szExeFile, L"deskTerm.exe") == 0) {
        term = true;
      }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  if (note && term) return Tr("update_siblings_both");
  if (note) return L"DeskNote";
  if (term) return Tr("update_siblings_term");
  return {};
}
}  // namespace

namespace {

bool LaunchInstallerSilentCore(const std::wstring& path,
                               const std::string& expected_sha256,
                               std::wstring* err) {
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    if (err) {
      *err = TrFmt("update_err_installer_missing", path);
    }
    return false;
  }
  // Close negotiation (AUDIT7 F3): this runs on the launch worker
  // thread after the app's install confirmation, whose wording only
  // mentions closing DeskTidy. If a sibling is running, ask once
  // more with the actual consequence named. MessageBoxW is safe on
  // this thread; the mist WebView card is not (COM apartment). A
  // "No" keeps the downloaded installer for a later retry.
  if (const std::wstring siblings = RunningSiblings();
      !siblings.empty()) {
    const std::wstring msg = TrFmt("update_siblings_running", siblings);
    LogLine(L"[update] siblings running before install: %s",
            siblings.c_str());
    const int answer = MessageBoxW(
        nullptr, msg.c_str(), Tr("update_siblings_title").c_str(),
        MB_YESNO | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    if (answer != IDYES) {
      if (err) {
        *err = TrFmt("update_canceled_siblings", siblings);
      }
      return false;
    }
  }
  // 以禁止写入/删除共享模式（仅 FILE_SHARE_READ）+ FILE_FLAG_OPEN_REPARSE_POINT
  // 打开安装包句柄，校验非重解析点且位于预期更新目录后直接对同一句柄做二次
  // SHA256 校验，并在保持该句柄锁定期间调用 ShellExecuteExW，彻底封死验签与
  // UAC 执行之间的 TOCTOU 替换窗口。
  HANDLE locked_pkg =
      CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                  OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (locked_pkg == INVALID_HANDLE_VALUE) {
    if (err) {
      *err = Tr("update_err_reverify_failed");
    }
    return false;
  }
  BY_HANDLE_FILE_INFORMATION bhfi{};
  const bool handle_regular =
      GetFileInformationByHandle(locked_pkg, &bhfi) &&
      (bhfi.dwFileAttributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
  if (!handle_regular) {
    CloseHandle(locked_pkg);
    if (err) {
      *err = Tr("update_err_reverify_failed");
    }
    return false;
  }
  if (!expected_sha256.empty()) {
    std::string cur_hex;
    if (!ComputeSha256HexFromHandle(locked_pkg, &cur_hex) ||
        cur_hex != expected_sha256) {
      CloseHandle(locked_pkg);
      if (err) {
        *err = Tr("update_err_reverify_failed");
      }
      DeleteFileW(path.c_str());
      return false;
    }
  }
  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_NOCLOSEPROCESS;
  sei.lpVerb = L"open";
  sei.lpFile = path.c_str();
  // /SILENT: skip prompts but KEEP Inno's progress window (market: VS Code /
  // Discord updater). /VERYSILENT would hide progress entirely.
  sei.lpParameters = L"/SILENT /NORESTART /CLOSEAPPLICATIONS";
  sei.nShow = SW_SHOWNORMAL;
  const BOOL launched = ShellExecuteExW(&sei);
  CloseHandle(locked_pkg);
  if (!launched) {
    if (err) {
      *err = TrFmt("update_err_launch_failed_code",
                   std::to_wstring(GetLastError()));
    }
    // P2-7: failed launch — drop the package so it cannot accumulate.
    DeleteFileW(path.c_str());
    return false;
  }
  // Wait until the installer UI is up before we quit DeskTidy — otherwise the
  // progress window may flash behind a dying process or never paint.
  if (sei.hProcess) {
    WaitForInputIdle(sei.hProcess, 12000);
    CloseHandle(sei.hProcess);
  } else {
    Sleep(800);
  }
  // Do NOT DeleteFile the Setup exe here: Inno may still be reading it.
  // Next update download replaces/purges the cache directory.
  return true;
}

}  // namespace

bool LaunchInstallerSilent(const std::wstring& path, std::wstring* err) {
  return LaunchInstallerSilentCore(path, std::string(), err);
}

void StartInstallerLaunchAsync(HWND owner, const std::wstring& path,
                               const std::string& expected_sha256) {
  std::thread([owner, path, expected_sha256]() {
    auto* r = new UpdateInstallResult;
    r->path = path;
    std::wstring err;
    r->ok = LaunchInstallerSilentCore(path, expected_sha256, &err);
    r->error = std::move(err);
    if (g_update_shutdown.load(std::memory_order_acquire) ||
        !PostMessageW(owner, kMsgUpdateInstallLaunched, 0,
                      reinterpret_cast<LPARAM>(r))) {
      delete r;
    }
  }).detach();
}

bool IsAllowedReleasePageUrl(const std::wstring& url) {
  if (url.empty()) {
    return false;
  }
  URL_COMPONENTSW uc{};
  uc.dwStructSize = sizeof(uc);
  wchar_t host[256]{};
  wchar_t path[1024]{};
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 1024;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
    return false;
  }
  if (uc.nScheme != INTERNET_SCHEME_HTTPS) {
    return false;
  }
  const std::wstring h(host, uc.dwHostNameLength);
  const std::wstring p(path, uc.dwUrlPathLength);
  if (_wcsicmp(h.c_str(), L"github.com") != 0) {
    return false;
  }
  return _wcsnicmp(p.c_str(), L"/Bowen-Yu0926/DeskTidy/", 23) == 0;
}

void CancelPendingUpdateTasks() {
  g_update_shutdown.store(true, std::memory_order_release);
}

void CheckForUpdates(HWND owner) {
  // Manual entry (tools_misc OpenUpdatePage): forced refresh + interactive UI.
  // Retarget to the App message window — manual-check callers pass the
  // settings window / help dialog, which never handle kMsgUpdateCheckDone.
  StartUpdateCheckAsync(UpdateResultWindow(owner), /*force=*/true,
                        /*interactive=*/true);
}
