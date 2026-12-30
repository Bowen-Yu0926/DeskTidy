#include "tool_paths.h"

#include "paths_util.h"

#include <Windows.h>

#include <cstdlib>
#include <string>

std::wstring ExeDir() { return NativeExeDir(); }

// Explicit PATH enumeration instead of SearchPathW: SearchPath
// searches the current directory first, so a planted ffmpeg.exe /
// fd.exe in whatever folder the process was launched from would
// win. Enumerate PATH entries ourselves, skipping empty, relative
// and current-directory entries; only absolute directories count.
std::wstring SearchPathExplicit(const wchar_t* leaf) {
  wchar_t* raw = nullptr;
  size_t len = 0;
  if (_wdupenv_s(&raw, &len, L"PATH") != 0 || !raw) return {};
  const std::wstring path(raw);
  free(raw);
  std::wstring cwd(MAX_PATH, L'\0');
  const DWORD cwd_n = GetCurrentDirectoryW(
      static_cast<DWORD>(cwd.size()), cwd.data());
  if (cwd_n > 0 && cwd_n < cwd.size()) {
    cwd.resize(cwd_n);
  } else {
    cwd.clear();
  }
  auto normalize = [](std::wstring d) {
    while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/')) {
      d.pop_back();
    }
    for (wchar_t& c : d) {
      if (c == L'/') c = L'\\';
    }
    return d;
  };
  const std::wstring cwd_norm = normalize(cwd);
  size_t pos = 0;
  while (pos <= path.size()) {
    const size_t semi = path.find(L';', pos);
    std::wstring dir = path.substr(
        pos, semi == std::wstring::npos ? std::wstring::npos
                                        : semi - pos);
    if (semi == std::wstring::npos) {
      pos = path.size() + 1;
    } else {
      pos = semi + 1;
    }
    // Strip optional surrounding quotes some installers add.
    if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"') {
      dir = dir.substr(1, dir.size() - 2);
    }
    if (dir.empty() || dir == L".") continue;
    const bool absolute =
        (dir.size() >= 3 && dir[1] == L':' &&
         (dir[2] == L'\\' || dir[2] == L'/')) ||
        (dir.size() >= 2 && dir[0] == L'\\' && dir[1] == L'\\');
    if (!absolute) continue;  // relative PATH entries are cwd-relative
    if (!cwd_norm.empty() &&
        _wcsicmp(normalize(dir).c_str(), cwd_norm.c_str()) == 0) {
      continue;
    }
    std::wstring candidate = dir;
    if (candidate.back() != L'\\' && candidate.back() != L'/') {
      candidate += L'\\';
    }
    candidate += leaf;
    const DWORD attrs =
        GetFileAttributesW(LongPathForWin32(candidate).c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      return candidate;
    }
  }
  return {};
}

namespace {

bool FileExists(const std::wstring& path) {
  const DWORD a = GetFileAttributesW(LongPathForWin32(path).c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring GetEnvW(const wchar_t* name) {
  wchar_t* v = nullptr;
  size_t len = 0;
  if (_wdupenv_s(&v, &len, name) != 0 || !v) {
    return {};
  }
  std::wstring out(v);
  free(v);
  return out;
}

std::wstring SearchCandidates(const std::wstring* cands, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (FileExists(cands[i])) {
      return cands[i];
    }
  }
  return {};
}

}  // namespace

std::vector<std::wstring> FindAllFfmpegExes() {
  const std::wstring dir = ExeDir();
  // Walk up a few levels for repo layout: native\build\Release -> repo\assets
  std::wstring up = dir;
  std::vector<std::wstring> out;
  auto add = [&](std::wstring p) {
    if (p.empty() || !FileExists(p)) return;
    for (const auto& existing : out) {
      if (_wcsicmp(existing.c_str(), p.c_str()) == 0) return;
    }
    out.push_back(std::move(p));
  };
  add(dir + L"\\ffmpeg.exe");
  add(dir + L"\\assets\\ffmpeg\\ffmpeg.exe");
  // On-demand fetch installs under the app data root (portable or LOCALAPPDATA).
  {
    const std::wstring data_dir = NativeDataDir();
    if (!data_dir.empty()) {
      add(data_dir + L"\\ffmpeg\\ffmpeg.exe");
    }
  }
  if (IsDevRuntime()) {
    for (int i = 0; i < 5; ++i) {
      const size_t slash = up.find_last_of(L'\\');
      if (slash == std::wstring::npos) {
        break;
      }
      up.resize(slash);
      add(up + L"\\assets\\ffmpeg\\ffmpeg.exe");
      add(up + L"\\ffmpeg\\ffmpeg.exe");
    }
  }
  // Runtime on-demand fetch location (Python ffmpeg_fetch parity).
  const std::wstring profile = GetEnvW(L"USERPROFILE");
  if (!profile.empty()) {
    add((profile + L"\\.desktidy\\ffmpeg\\ffmpeg.exe"));
  }
  const std::wstring local = GetEnvW(L"LOCALAPPDATA");
  if (!local.empty()) {
    add((local + L"\\DeskTidyNative\\ffmpeg\\ffmpeg.exe"));
  }
  const std::wstring pf = GetEnvW(L"ProgramFiles");
  if (!pf.empty()) {
    add((pf + L"\\ffmpeg\\bin\\ffmpeg.exe"));
  }
  const std::wstring pfx = GetEnvW(L"ProgramFiles(x86)");
  if (!pfx.empty()) {
    add((pfx + L"\\ffmpeg\\bin\\ffmpeg.exe"));
  }
  if (!local.empty()) {
    add((local +
         L"\\Microsoft\\WinGet\\Links\\ffmpeg.exe"));
  }
  // PATH lookup via explicit enumeration (skips cwd, see above)
  const std::wstring found = SearchPathExplicit(L"ffmpeg.exe");
  if (!found.empty()) {
    add(found);
  }
  return out;
}

std::wstring FindFfmpegExe() {
  const auto all = FindAllFfmpegExes();
  return all.empty() ? std::wstring() : all.front();
}

std::wstring FindFdExe() {
  const std::wstring dir = ExeDir();
  std::wstring up = dir;
  std::wstring candidates_storage[12];
  size_t n = 0;
  auto add = [&](std::wstring p) {
    if (n < 12) {
      candidates_storage[n++] = std::move(p);
    }
  };
  add(dir + L"\\fd.exe");
  add(dir + L"\\assets\\fd\\fd.exe");
  if (IsDevRuntime()) {
    for (int i = 0; i < 5; ++i) {
      const size_t slash = up.find_last_of(L'\\');
      if (slash == std::wstring::npos) {
        break;
      }
      up.resize(slash);
      add(up + L"\\assets\\fd\\fd.exe");
    }
  }
  const std::wstring found = SearchPathExplicit(L"fd.exe");
  if (!found.empty()) {
    add(found);
  }
  return SearchCandidates(candidates_storage, n);
}
