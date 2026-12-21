#pragma once

// DeskNote text/path classification model, extracted verbatim from the
// anonymous namespace at the top of notes_window.cpp (split step 1, see
// docs/NOTES_WINDOW_SPLIT.md). Header-only pure logic, no Win32 — also
// runs on Linux:
//   g++ -std=c++17 -I native/src native/tests/test_notes_text_model.cpp
// The only edits vs. the original bodies are the two _wcsicmp checks
// (IsHostsPath / PathIsMarkdownFile) rewritten as ASCII-fold compares;
// both targets are pure ASCII so results are identical for all inputs.

#include <string>

namespace notestext {

inline bool PathLooksCloudNotes(const std::wstring& path) {
  // Local files landed by「转本地」live under …\云笔记\…
  std::wstring lower = path;
  for (auto& c : lower) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    if (c == L'/') {
      c = L'\\';
    }
  }
  return lower.find(L"\\云笔记\\") != std::wstring::npos;
}

inline bool IsOnlineNotePath(const std::wstring& path) {
  return path.rfind(L"online://", 0) == 0;
}

// "# \n\n" / whitespace only — WW boot seed, not real note content.
inline bool LooksLikeEmptyMarkdownSeed(const std::wstring& md) {
  size_t i = 0;
  while (i < md.size() &&
         (md[i] == L' ' || md[i] == L'\t' || md[i] == L'\r' || md[i] == L'\n' ||
          md[i] == L'\xFEFF')) {
    ++i;
  }
  if (i < md.size() && md[i] == L'#') {
    ++i;
    while (i < md.size() && (md[i] == L' ' || md[i] == L'\t')) {
      ++i;
    }
  }
  while (i < md.size() &&
         (md[i] == L' ' || md[i] == L'\t' || md[i] == L'\r' || md[i] == L'\n')) {
    ++i;
  }
  return i >= md.size();
}

inline void CountTextStats(const std::wstring& text, int* chars, int* words) {
  int c = 0;
  int w = 0;
  bool in_word = false;
  for (wchar_t ch : text) {
    if (ch == L'\r') {
      continue;
    }
    ++c;
    const bool space = ch == L' ' || ch == L'\t' || ch == L'\n' ||
                       ch == 0x3000 || ch == L'\u2029';
    if (space) {
      in_word = false;
    } else if (!in_word) {
      in_word = true;
      ++w;
    }
  }
  if (chars) {
    *chars = c;
  }
  if (words) {
    *words = w;
  }
}

inline bool IsImageDropSuffix(const std::wstring& lower) {
  return lower == L".png" || lower == L".jpg" || lower == L".jpeg" ||
         lower == L".gif" || lower == L".bmp" || lower == L".webp" ||
         lower == L".tif" || lower == L".tiff";
}

// Suffixes the editor can open (mirrors Python notepad.py NOTE_OPEN_SUFFIXES).
inline bool IsOpenableSuffix(const std::wstring& lower) {
  static const wchar_t* kSfx[] = {
      L".txt",    L".text",  L".md",     L".markdown", L".log",   L".csv",
      L".tsv",    L".json",  L".xml",    L".yml",      L".yaml",  L".toml",
      L".ini",    L".cfg",   L".conf",   L".config",   L".env",   L".properties",
      L".py",     L".pyw",   L".pyi",    L".js",       L".mjs",   L".cjs",
      L".ts",     L".tsx",   L".jsx",    L".css",      L".scss",  L".less",
      L".html",   L".htm",   L".xhtml",  L".vue",      L".java",  L".c",
      L".h",      L".cpp",   L".hpp",    L".cc",       L".cs",    L".go",
      L".rs",     L".rb",    L".php",    L".sql",      L".sh",    L".bash",
      L".zsh",    L".ps1",   L".psm1",   L".bat",      L".cmd",   L".vbs",
      L".gitignore", L".gitattributes", L".editorconfig", L".dockerfile",
      L".makefile", L".cmake", L".gradle", L".r",        L".lua",   L".pl",
      L".swift",  L".kt",    L".kts",    L".dart",     L".jsonc", L".json5",
      L".svg",    L".tex",   L".rst",    L".adoc",     L".nfo",   L".diz",
      L".reg",    L".inf",   L".url",    L".eml",      L".ics",   L".rtf",
  };
  for (const wchar_t* sfx : kSfx) {
    if (lower == sfx) {
      return true;
    }
  }
  return false;
}

inline std::wstring LowerSuffix(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  const size_t base = (slash == std::wstring::npos) ? 0 : slash + 1;
  const size_t dot = path.find_last_of(L'.');
  if (dot == std::wstring::npos || dot < base) {
    return {};
  }
  std::wstring sfx = path.substr(dot);
  for (auto& c : sfx) {
    if (c >= L'A' && c <= L'Z') {
      c += (L'a' - L'A');
    }
  }
  return sfx;
}

inline std::wstring FileBaseName(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  return (slash == std::wstring::npos) ? path : path.substr(slash + 1);
}

inline bool IsHostsPath(const std::wstring& path) {
  // ASCII fold only: the target name is pure ASCII, so this matches the
  // previous _wcsicmp result for every possible basename.
  const std::wstring base = FileBaseName(path);
  const wchar_t* want = L"hosts";
  if (base.size() != 5) return false;
  for (size_t i = 0; i < 5; ++i) {
    wchar_t c = base[i];
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    if (c != want[i]) return false;
  }
  return true;
}

// RichEdit 会把 CRLF 规范成 LF（有时只留 CR）；比较内容时统一当作 \n，
// 真正写回时仍用 CRLF，保持系统 hosts 的单字节/双字节文本语义。
inline std::wstring NormalizeNewlinesForCompare(const std::wstring& s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t c : s) {
    if (c != L'\r') {
      out.push_back(c);
    }
  }
  return out;
}

inline std::wstring HostsTextForWrite(const std::wstring& text) {
  std::wstring out;
  out.reserve(text.size() + 16);
  for (wchar_t c : text) {
    if (c == L'\r') {
      continue;
    }
    if (c == L'\n') {
      out.push_back(L'\r');
    }
    out.push_back(c);
  }
  return out;
}

// Typora-class chrome (title strip / WW / title→filename) — .md only.
inline bool PathIsMarkdownFile(const std::wstring& path) {
  if (IsOnlineNotePath(path)) {
    return true;
  }
  // ASCII-fold suffix compare (targets are pure ASCII; equivalent to the
  // previous _wcsicmp checks).
  auto ends_with_fold = [&path](const wchar_t* sfx, size_t n) {
    if (path.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
      wchar_t c = path[path.size() - n + i];
      if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
      if (c != sfx[i]) return false;
    }
    return true;
  };
  if (ends_with_fold(L".md", 3) || ends_with_fold(L".markdown", 9)) {
    return true;
  }
  return false;
}

inline bool IsOpenablePath(const std::wstring& path) {
  if (IsOnlineNotePath(path)) {
    return true;
  }
  if (IsHostsPath(path)) {
    return true;
  }
  return IsOpenableSuffix(LowerSuffix(path));
}

}  // namespace notestext
