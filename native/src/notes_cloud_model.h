#pragma once

// Notes cloud-sync pure logic (path/uid/account normalisation, body
// fingerprint, cross-account usability guards), extracted verbatim from
// notes_cloud_sync.cpp. Header-only, no Win32 — also runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_notes_cloud_model.cpp
// Only edit vs. the original bodies: the fingerprint's swprintf_s
// "%016llx" is spelled out as a hex loop (identical output). The FNV
// constants are preserved exactly as shipped — changing them would
// invalidate every stored fingerprint.

#include "notes_cloud_sync.h"  // NoteCloudLink / NoteCloudPendingDelete

#include <cstddef>
#include <string>

namespace cloudmodel {

inline std::wstring NormPath(std::wstring p) {
  for (auto& c : p) {
    if (c == L'/') {
      c = L'\\';
    }
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  while (!p.empty() && (p.back() == L'\\' || p.back() == L' ')) {
    p.pop_back();
  }
  return p;
}

inline std::wstring NormUid(const std::wstring& u) {
  std::wstring out;
  out.reserve(u.size());
  for (wchar_t c : u) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
        c == L'-' || c == L'_') {
      out.push_back(c);
    }
  }
  if (out.size() < 8 || out.size() > 64) {
    return {};
  }
  return out;
}

inline std::wstring NoteCloudNormalizeAccount(const std::wstring& login) {
  std::wstring out;
  out.reserve(login.size());
  for (wchar_t c : login) {
    if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') {
      continue;
    }
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    out.push_back(c);
  }
  return out;
}

inline std::wstring NoteCloudBodyFingerprint(const std::wstring& body) {
  // FNV-1a 64 over newline-normalised text; trailing blank lines ignored so
  // a server-side trim does not read as a remote edit.
  unsigned long long h = 1469598103934665603ull;
  size_t end = body.size();
  while (end > 0 && (body[end - 1] == L'\n' || body[end - 1] == L'\r' ||
                     body[end - 1] == L' ' || body[end - 1] == L'\t')) {
    --end;
  }
  for (size_t i = 0; i < end; ++i) {
    const wchar_t ch = body[i];
    if (ch == L'\r') {
      continue;
    }
    h ^= static_cast<unsigned long long>(static_cast<unsigned short>(ch));
    h *= 1099511628211ull;
  }
  // %016llx, spelled out so the model needs no CRT secure-format call.
  static constexpr wchar_t kHex[] = L"0123456789abcdef";
  std::wstring out(16, L'0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<size_t>(i)] = kHex[h & 0xF];
    h >>= 4;
  }
  return out;
}

// Cross-account guards, parameterised on the current account so the
// "legacy empty-account link must never sync under the next login" rule
// is testable without a live session. The *ForCurrent wrappers in
// notes_cloud_sync.cpp pass NoteCloudCurrentAccount().
inline bool LinkUsableForAccount(const NoteCloudLink& link,
                                 const std::wstring& current) {
  if (!link.sync || link.note_id <= 0 || link.account.empty()) {
    return false;
  }
  return !current.empty() && link.account == current;
}

inline bool PendingDeleteUsableForAccount(
    const NoteCloudPendingDelete& d, const std::wstring& current) {
  if (d.note_id <= 0 || d.account.empty()) {
    return false;
  }
  return !current.empty() && d.account == current;
}

}  // namespace cloudmodel
