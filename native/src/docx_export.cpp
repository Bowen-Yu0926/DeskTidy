#include "docx_export.h"

#include "ipc_guard.h"
#include "log.h"
#include "paths_util.h"

#include <Windows.h>
#include <bcrypt.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct ImgItem {
  std::wstring original_src;
  std::wstring disk_path;
  std::wstring media_filename;
  std::string rel_id;
  std::string ext_lower;
  int width_px = 600;
  int height_px = 400;
};

std::string XmlEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 16);
  for (unsigned char uc : s) {
    // 剔除 XML 1.0 非法控制字符（仅允许 TAB/LF/CR）
    if (uc < 0x20 && uc != '\t' && uc != '\n' && uc != '\r') {
      continue;
    }
    switch (uc) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out.push_back(static_cast<char>(uc)); break;
    }
  }
  return out;
}

std::string DecodeHtmlEntities(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  size_t i = 0;
  while (i < in.size()) {
    if (in[i] == '&') {
      size_t semi = in.find(';', i + 1);
      if (semi != std::string::npos && semi - i <= 10) {
        std::string ent = in.substr(i, semi - i + 1);
        if (ent == "&#x20;" || ent == "&#32;" || ent == "&nbsp;") {
          out.push_back(' ');
          i = semi + 1;
          continue;
        }
        if (ent == "&lt;") {
          out.push_back('<');
          i = semi + 1;
          continue;
        }
        if (ent == "&gt;") {
          out.push_back('>');
          i = semi + 1;
          continue;
        }
        if (ent == "&quot;") {
          out.push_back('"');
          i = semi + 1;
          continue;
        }
        if (ent == "&apos;") {
          out.push_back('\'');
          i = semi + 1;
          continue;
        }
        if (ent == "&amp;") {
          out.push_back('&');
          i = semi + 1;
          continue;
        }
        if (ent.size() >= 4 && ent[1] == '#') {
          const bool is_hex = (ent[2] == 'x' || ent[2] == 'X');
          const char* num_start = ent.c_str() + (is_hex ? 3 : 2);
          const unsigned char first_ch = static_cast<unsigned char>(*num_start);
          const bool valid_start =
              is_hex ? (std::isxdigit(first_ch) != 0)
                     : (std::isdigit(first_ch) != 0);
          char* end_ptr = nullptr;
          long code = valid_start ? strtol(num_start, &end_ptr, is_hex ? 16 : 10) : 0;
          const bool valid_num =
              valid_start && end_ptr && end_ptr > num_start &&
              *end_ptr == ';' && *(end_ptr + 1) == '\0' &&
              code > 0 && code <= 0x10FFFF;
          if (valid_num && code < 128) {
            out.push_back(static_cast<char>(code));
            i = semi + 1;
            continue;
          } else if (valid_num && code >= 128) {
            std::wstring ws;
            if (code <= 0xFFFF) {
              if (code < 0xD800 || code > 0xDFFF) {
                ws.push_back(static_cast<wchar_t>(code));
              }
            } else {
              const unsigned cp = static_cast<unsigned>(code) - 0x10000u;
              ws.push_back(static_cast<wchar_t>(0xD800u + (cp >> 10)));
              ws.push_back(static_cast<wchar_t>(0xDC00u + (cp & 0x3FFu)));
            }
            if (!ws.empty()) {
              out += NarrowUtf8(ws);
            }
            i = semi + 1;
            continue;
          }
        }
      }
    }
    out.push_back(in[i++]);
  }
  return out;
}

std::wstring PercentDecodeUriToWide(const std::wstring& in) {
  if (in.find(L'%') == std::wstring::npos) {
    return in;
  }
  const std::string utf8 = NarrowUtf8(in);
  std::string decoded;
  decoded.reserve(utf8.size());
  auto hex_val = [](char ch) -> int {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
  };
  for (size_t i = 0; i < utf8.size(); ++i) {
    if (utf8[i] == '%' && i + 2 < utf8.size()) {
      const int hi = hex_val(utf8[i + 1]);
      const int lo = hex_val(utf8[i + 2]);
      if (hi >= 0 && lo >= 0) {
        decoded.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    decoded.push_back(utf8[i]);
  }
  return WidenUtf8(decoded);
}

// 统一解析 Markdown 图片语法 `![alt](target)`，支持 `<...>` 包裹及路径内平衡括号，
// 返回结束 `)` 的下一个位置；失败返回 npos。
size_t ParseMarkdownImageAt(const std::wstring& text, size_t start,
                            std::wstring* out_raw_target) {
  if (start + 4 > text.size() || text[start] != L'!' || text[start + 1] != L'[') {
    return std::wstring::npos;
  }
  size_t p = start + 2;
  while (p < text.size() && text[p] != L']') {
    if (text[p] == L'\\' && p + 1 < text.size()) {
      p += 2;
    } else if (text[p] == L'\n') {
      return std::wstring::npos;
    } else {
      ++p;
    }
  }
  if (p >= text.size() || p + 1 >= text.size() || text[p + 1] != L'(') {
    return std::wstring::npos;
  }
  const size_t body_start = p + 2;
  p = body_start;
  while (p < text.size() && (text[p] == L' ' || text[p] == L'\t')) {
    ++p;
  }
  bool in_angle = false;
  if (p < text.size() && text[p] == L'<') {
    in_angle = true;
    ++p;
  }
  int paren_depth = 0;
  while (p < text.size()) {
    const wchar_t c = text[p];
    if (c == L'\n') {
      return std::wstring::npos;
    }
    if (c == L'\\' && p + 1 < text.size()) {
      p += 2;
      continue;
    }
    if (in_angle) {
      if (c == L'>') {
        in_angle = false;
      }
      ++p;
      continue;
    }
    if (c == L'(') {
      ++paren_depth;
    } else if (c == L')') {
      if (paren_depth == 0) {
        if (out_raw_target) {
          *out_raw_target = text.substr(body_start, p - body_start);
        }
        return p + 1;
      }
      --paren_depth;
    }
    ++p;
  }
  return std::wstring::npos;
}

std::wstring ProbeImagePath(const std::wstring& src, const std::wstring& base_dir) {
  if (src.empty() || src.rfind(L"http://", 0) == 0 || src.rfind(L"https://", 0) == 0 ||
      src.rfind(L"data:", 0) == 0 || src[0] == L'#') {
    return L"";
  }
  std::wstring s = src;
  if (s.rfind(L"file:///", 0) == 0) {
    s = s.substr(8);
  }
  auto probe_one = [&](const std::wstring& cand) -> std::wstring {
    std::wstring norm = cand;
    for (auto& c : norm) if (c == L'/') c = L'\\';

    // Containment (AUDIT3 P1-4): DOCX export embeds the file, so only
    // images inside the note's directory (incl. its assets/) qualify.
    auto is_real_file = [&](const std::wstring& path) {
      return !base_dir.empty() &&
             ipcguard::ExistingImageWithinDirs(path, {base_dir});
    };
    if (norm.size() >= 2 && norm[1] == L':') {
      if (is_real_file(norm)) {
        return norm;
      }
    }
    if (!base_dir.empty()) {
      std::wstring p1 = JoinPath(base_dir, norm);
      if (is_real_file(p1)) {
        return p1;
      }
      size_t sl = norm.find_last_of(L"\\/");
      std::wstring leaf = (sl == std::wstring::npos) ? norm : norm.substr(sl + 1);
      std::wstring p2 = JoinPath(JoinPath(base_dir, L"assets"), leaf);
      if (is_real_file(p2)) {
        return p2;
      }
    }
    return L"";
  };

  // 先试原始路径，再试 RFC 3986 百分号解码后的路径（处理 %20 和中文 UTF-8 编码）。
  std::wstring hit = probe_one(s);
  if (!hit.empty()) {
    return hit;
  }
  const std::wstring decoded = PercentDecodeUriToWide(s);
  if (decoded != s) {
    return probe_one(decoded);
  }
  return L"";
}

std::wstring ParseMarkdownImageSrc(std::wstring raw) {
  while (!raw.empty() &&
         (raw.front() == L' ' || raw.front() == L'\t' || raw.front() == L'\r')) {
    raw.erase(raw.begin());
  }
  while (!raw.empty() &&
         (raw.back() == L' ' || raw.back() == L'\t' || raw.back() == L'\r')) {
    raw.pop_back();
  }
  if (!raw.empty() && raw.front() == L'<') {
    const size_t close = raw.find(L'>');
    if (close != std::wstring::npos) {
      raw = raw.substr(1, close - 1);
    } else {
      raw.erase(raw.begin());
    }
  } else {
    // 仅剥离 Markdown 可选标题（"title" 或 'title'），保留本地路径中的空格。
    const size_t q = raw.find_first_of(L"\"'");
    if (q != std::wstring::npos) {
      size_t cut = q;
      while (cut > 0 && (raw[cut - 1] == L' ' || raw[cut - 1] == L'\t')) {
        --cut;
      }
      if (cut > 0 && cut < q) {
        raw.resize(cut);
      }
    }
  }
  while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'"')) {
    raw.erase(raw.begin());
  }
  while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'"')) {
    raw.pop_back();
  }
  return raw;
}

bool ReadImageSizeGdiplus(const std::wstring& disk_path, int* w, int* h) {
  if (!w || !h) return false;
  *w = 600;
  *h = 400;
  Gdiplus::Bitmap bmp(disk_path.c_str());
  if (bmp.GetLastStatus() == Gdiplus::Ok) {
    int bw = static_cast<int>(bmp.GetWidth());
    int bh = static_cast<int>(bmp.GetHeight());
    if (bw > 0 && bh > 0) {
      *w = bw;
      *h = bh;
      return true;
    }
  }
  return false;
}

std::string ExtOfPath(const std::wstring& p) {
  const size_t slash = p.find_last_of(L"\\/");
  const size_t dot = p.find_last_of(L'.');
  if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
    return "png";
  }
  std::string s = NarrowUtf8(p.substr(dot + 1));
  for (auto& c : s) {
    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  }
  if (s == "jpg") s = "jpeg";
  if (s == "png" || s == "jpeg" || s == "gif" || s == "bmp" || s == "webp" ||
      s == "tif" || s == "tiff" || s == "svg") {
    return s;
  }
  return "png";
}

// AUDIT2 P0-3: the DOCX staging directory used to be
// %TEMP%\desktidy_docx_<pid>_<tick> and was recursively deleted before use,
// so a pre-planted junction at the predictable name turned the cleanup
// (and the staging writes) into writes/deletes inside the junction target.
// Now: 128-bit random name, exclusive creation (CreateDirectoryW fails if
// anything already sits there), and a delete that validates the root is
// the directory we created under %TEMP% and never follows a reparse point.

// Cryptographic random hex token; empty on RNG failure (fail closed, never
// fall back to a predictable PID/tick name).
std::wstring RandomHexToken(size_t num_bytes) {
  std::vector<unsigned char> buf(num_bytes);
  if (BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return {};
  }
  static constexpr wchar_t kHex[] = L"0123456789abcdef";
  std::wstring out;
  out.reserve(num_bytes * 2);
  for (unsigned char c : buf) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0xF]);
  }
  return out;
}

// Absolute long-path form without trailing slash, for prefix comparisons
// (%TEMP% often arrives as an 8.3 short path).
std::wstring CanonicalDirPath(const std::wstring& path) {
  wchar_t buf[MAX_PATH * 4] = {};
  constexpr DWORD kBuf = static_cast<DWORD>(MAX_PATH * 4);
  std::wstring out = path;
  DWORD n = GetFullPathNameW(path.c_str(), kBuf, buf, nullptr);
  if (n != 0 && n < kBuf) {
    out = buf;
  }
  n = GetLongPathNameW(out.c_str(), buf, kBuf);
  if (n != 0 && n < kBuf) {
    out = buf;
  }
  if (out.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    out = L"\\\\" + out.substr(8);
  } else if (out.rfind(L"\\\\?\\", 0) == 0) {
    out = out.substr(4);
  }
  while (out.size() > 3 && out.back() == L'\\') {
    out.pop_back();
  }
  return out;
}

bool PathWithinDir(const std::wstring& path, const std::wstring& dir) {
  const std::wstring p = CanonicalDirPath(path);
  const std::wstring d = CanonicalDirPath(dir);
  if (p.size() <= d.size() ||
      _wcsnicmp(p.c_str(), d.c_str(), d.size()) != 0) {
    return false;
  }
  return p[d.size()] == L'\\';
}

// Create parent\desktidy_docx_<random> exclusively; retry on collision.
bool CreateExclusiveTempDir(const std::wstring& parent, std::wstring* out) {
  for (int attempt = 0; attempt < 16; ++attempt) {
    const std::wstring token = RandomHexToken(16);
    if (token.empty()) {
      return false;
    }
    const std::wstring dir = parent + L"desktidy_docx_" + token;
    if (CreateDirectoryW(dir.c_str(), nullptr)) {
      const DWORD attr = GetFileAttributesW(dir.c_str());
      if (attr != INVALID_FILE_ATTRIBUTES &&
          (attr & FILE_ATTRIBUTE_DIRECTORY) &&
          !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        *out = dir;
        return true;
      }
      // Swapped for a link between create and check: remove the link
      // itself (RemoveDirectoryW never follows it) and fail closed.
      RemoveDirectoryW(dir.c_str());
      return false;
    }
    if (GetLastError() != ERROR_ALREADY_EXISTS) {
      return false;
    }
  }
  return false;
}

// Recursively delete a staging tree we created. Refuses unless root is a
// non-reparse directory directly under expected_parent with our prefix;
// every child must stay inside root, and reparse points (junction/symlink)
// are unlinked themselves, never followed into their target.
bool RemoveTempTree(const std::wstring& root,
                    const std::wstring& expected_parent) {
  const std::wstring canon_root = CanonicalDirPath(root);
  const std::wstring canon_parent = CanonicalDirPath(expected_parent);
  const size_t slash = canon_root.find_last_of(L'\\');
  if (slash == std::wstring::npos ||
      _wcsicmp(canon_root.substr(0, slash).c_str(), canon_parent.c_str()) !=
          0 ||
      canon_root.compare(slash + 1, 14, L"desktidy_docx_") != 0) {
    return false;
  }
  const DWORD root_attr = GetFileAttributesW(root.c_str());
  if (root_attr == INVALID_FILE_ATTRIBUTES) {
    return true;  // already gone
  }
  if (!(root_attr & FILE_ATTRIBUTE_DIRECTORY) ||
      (root_attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
    return false;  // not the directory we created: touch nothing
  }
  std::function<bool(const std::wstring&, int)> wipe =
      [&](const std::wstring& dir, int depth) -> bool {
    if (depth > 16) {
      return false;
    }
    bool ok = true;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (wcscmp(fd.cFileName, L".") == 0 ||
            wcscmp(fd.cFileName, L"..") == 0) {
          continue;
        }
        const std::wstring sub = dir + L"\\" + fd.cFileName;
        if (!PathWithinDir(sub, root)) {
          ok = false;
          continue;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
          // Unlink the junction/symlink itself only.
          const bool removed =
              (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                  ? RemoveDirectoryW(sub.c_str()) != FALSE
                  : DeleteFileW(sub.c_str()) != FALSE;
          ok = removed && ok;
        } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          ok = wipe(sub, depth + 1) && ok;
        } else {
          if (!DeleteFileW(sub.c_str())) {
            // Copied media can inherit read-only from the source image.
            SetFileAttributesW(sub.c_str(), FILE_ATTRIBUTE_NORMAL);
            ok = DeleteFileW(sub.c_str()) != FALSE && ok;
          }
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    ok = RemoveDirectoryW(dir.c_str()) != FALSE && ok;
    return ok;
  };
  return wipe(root, 0);
}

struct RunToken {
  std::string text;
  bool bold = false;
  bool italic = false;
  bool code = false;
  bool strike = false;
};

std::vector<RunToken> ParseInlineMarkdown(const std::string& line) {
  std::vector<RunToken> runs;
  if (line.empty()) {
    return runs;
  }
  size_t i = 0;
  std::string cur;
  bool bold = false;
  bool italic = false;
  bool code = false;
  bool strike = false;

  auto flush = [&]() {
    if (!cur.empty()) {
      RunToken r;
      r.text = cur;
      r.bold = bold;
      r.italic = italic;
      r.code = code;
      r.strike = strike;
      runs.push_back(r);
      cur.clear();
    }
  };

  while (i < line.size()) {
    if (!code && line[i] == '`') {
      flush();
      code = true;
      ++i;
      while (i < line.size() && line[i] != '`') {
        cur.push_back(line[i++]);
      }
      flush();
      code = false;
      if (i < line.size() && line[i] == '`') {
        ++i;
      }
      continue;
    }
    if (!code && i + 1 < line.size() && line[i] == '*' && line[i + 1] == '*') {
      flush();
      bold = !bold;
      i += 2;
      continue;
    }
    if (!code && i + 1 < line.size() && line[i] == '~' && line[i + 1] == '~') {
      flush();
      strike = !strike;
      i += 2;
      continue;
    }
    if (!code && line[i] == '*') {
      flush();
      italic = !italic;
      ++i;
      continue;
    }
    cur.push_back(line[i++]);
  }
  flush();
  return runs;
}

std::string RenderRunsToXml(const std::vector<RunToken>& runs) {
  std::string xml;
  for (const auto& r : runs) {
    if (r.text.empty()) continue;
    xml += "<w:r><w:rPr>";
    if (r.code) {
      xml += "<w:rFonts w:ascii=\"Consolas\" w:hAnsi=\"Consolas\" w:eastAsia=\"Microsoft YaHei\"/>";
      xml += "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"F0F2F5\"/>";
      xml += "<w:color w:val=\"C7254E\"/>";
      xml += "<w:sz w:val=\"20\"/><w:szCs w:val=\"20\"/>";
    } else {
      xml += "<w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/>";
    }
    if (r.bold) xml += "<w:b/><w:bCs/>";
    if (r.italic) xml += "<w:i/><w:iCs/>";
    if (r.strike) xml += "<w:strike/>";
    xml += "</w:rPr>";
    xml += "<w:t xml:space=\"preserve\">" + XmlEscape(r.text) + "</w:t></w:r>";
  }
  return xml;
}

}  // namespace

bool ExportMarkdownToDocx(const std::wstring& md_text,
                          const std::wstring& title,
                          const std::wstring& base_dir,
                          const std::wstring& dst_docx_path,
                          std::wstring* err, int* images_embedded,
                          int* images_missing) {
  if (images_embedded) *images_embedded = 0;
  if (images_missing) *images_missing = 0;
  if (dst_docx_path.empty()) {
    if (err) *err = L"目标保存路径为空。";
    return false;
  }

  // Clean title extensions (.md, .markdown, .txt)
  std::wstring clean_title = title;
  for (auto& ch : clean_title) {
    if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
        ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
      ch = L'_';
    }
  }
  if (clean_title.size() >= 3 && _wcsicmp(clean_title.c_str() + clean_title.size() - 3, L".md") == 0) {
    clean_title.resize(clean_title.size() - 3);
  } else if (clean_title.size() >= 9 && _wcsicmp(clean_title.c_str() + clean_title.size() - 9, L".markdown") == 0) {
    clean_title.resize(clean_title.size() - 9);
  } else if (clean_title.size() >= 4 && _wcsicmp(clean_title.c_str() + clean_title.size() - 4, L".txt") == 0) {
    clean_title.resize(clean_title.size() - 4);
  }
  while (!clean_title.empty() && (clean_title.front() == L' ' || clean_title.front() == L'\t')) clean_title.erase(clean_title.begin());
  while (!clean_title.empty() && (clean_title.back() == L' ' || clean_title.back() == L'\t')) clean_title.pop_back();

  // 1. Prepare temp directory: unpredictable name, exclusive creation.
  // Never delete-or-adopt a pre-existing directory at a guessed name
  // (AUDIT2 P0-3: pre-planted junction -> recursive delete of its target).
  wchar_t sys_tmp_buf[MAX_PATH] = {};
  if (!GetTempPathW(MAX_PATH, sys_tmp_buf) || !sys_tmp_buf[0]) {
    if (err) *err = L"无法定位临时目录。";
    return false;
  }
  std::wstring sys_tmp = sys_tmp_buf;
  if (sys_tmp.back() != L'\\') {
    sys_tmp.push_back(L'\\');
  }
  std::wstring tmp_root;
  if (!CreateExclusiveTempDir(sys_tmp, &tmp_root)) {
    if (err) *err = L"无法创建 DOCX 临时目录。";
    return false;
  }
  auto cleanup_tmp = [&]() { RemoveTempTree(tmp_root, sys_tmp); };
  if (PathWithinDir(dst_docx_path, tmp_root) ||
      _wcsicmp(CanonicalDirPath(dst_docx_path).c_str(),
               CanonicalDirPath(tmp_root).c_str()) == 0) {
    cleanup_tmp();
    if (err) *err = L"目标路径位于临时目录内，已取消导出。";
    return false;
  }

  const std::wstring rels_dir = tmp_root + L"\\_rels";
  const std::wstring word_dir = tmp_root + L"\\word";
  const std::wstring word_rels_dir = word_dir + L"\\_rels";
  const std::wstring word_media_dir = word_dir + L"\\media";
  // Fresh exclusive root: every subdir must be newly created by us. A
  // failure (incl. already-exists) means the tree is not solely ours.
  if (!CreateDirectoryW(rels_dir.c_str(), nullptr) ||
      !CreateDirectoryW(word_dir.c_str(), nullptr) ||
      !CreateDirectoryW(word_rels_dir.c_str(), nullptr) ||
      !CreateDirectoryW(word_media_dir.c_str(), nullptr)) {
    cleanup_tmp();
    if (err) *err = L"无法创建 DOCX 临时子目录。";
    return false;
  }

  // 2. Discover and copy images
  std::vector<ImgItem> images;
  // Unique references that could not be embedded (missing/remote/copy
  // failure), reported to the caller so export success stays honest.
  std::vector<std::wstring> missing_srcs;
  auto note_missing = [&](const std::wstring& raw_src) {
    for (const auto& s : missing_srcs) {
      if (s == raw_src) return;
    }
    missing_srcs.push_back(raw_src);
  };
  auto find_image = [&](const std::wstring& raw_src) -> size_t {
    for (size_t k = 0; k < images.size(); ++k) {
      if (images[k].original_src == raw_src) return k;
    }
    std::wstring disk_p = ProbeImagePath(raw_src, base_dir);
    const DWORD attr =
        disk_p.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(disk_p.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
      note_missing(raw_src);
      return static_cast<size_t>(-1);
    }
    ImgItem item;
    item.original_src = raw_src;
    item.disk_path = disk_p;
    item.ext_lower = ExtOfPath(disk_p);
    const size_t idx = images.size() + 1;
    item.rel_id = "rIdImg" + std::to_string(idx);
    item.media_filename = L"image" + std::to_wstring(idx) + L"." + WidenUtf8(item.ext_lower);
    ReadImageSizeGdiplus(disk_p, &item.width_px, &item.height_px);

    std::wstring target_media = word_media_dir + L"\\" + item.media_filename;
    if (!CopyFileW(disk_p.c_str(), target_media.c_str(), TRUE)) {
      note_missing(raw_src);
      return static_cast<size_t>(-1);
    }

    images.push_back(item);
    return images.size() - 1;
  };

  // Pre-scan text for images（跳过 fenced code block，与正文渲染共用解析器）
  {
    std::istringstream pre_stream(NarrowUtf8(md_text));
    std::string pre_line;
    bool pre_in_code = false;
    while (std::getline(pre_stream, pre_line)) {
      while (!pre_line.empty() &&
             (pre_line.back() == '\r' || pre_line.back() == '\n')) {
        pre_line.pop_back();
      }
      if (pre_line.rfind("```", 0) == 0) {
        pre_in_code = !pre_in_code;
        continue;
      }
      if (pre_in_code) {
        continue;
      }
      const std::wstring wline = WidenUtf8(DecodeHtmlEntities(pre_line));
      size_t pos = 0;
      while ((pos = wline.find(L"![", pos)) != std::wstring::npos) {
        std::wstring raw_target;
        const size_t next = ParseMarkdownImageAt(wline, pos, &raw_target);
        if (next != std::wstring::npos) {
          const std::wstring raw_src = ParseMarkdownImageSrc(raw_target);
          if (!raw_src.empty()) {
            find_image(raw_src);
          }
          pos = next;
          continue;
        }
        pos += 2;
      }
    }
  }

  if (images_embedded) {
    *images_embedded = static_cast<int>(images.size());
  }
  if (images_missing) {
    *images_missing = static_cast<int>(missing_srcs.size());
  }

  // 3. Write [Content_Types].xml
  {
    std::ofstream ct(tmp_root + L"\\[Content_Types].xml", std::ios::binary);
    ct << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
    ct << "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">\n";
    ct << "  <Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>\n";
    ct << "  <Default Extension=\"xml\" ContentType=\"application/xml\"/>\n";
    ct << "  <Default Extension=\"png\" ContentType=\"image/png\"/>\n";
    ct << "  <Default Extension=\"jpeg\" ContentType=\"image/jpeg\"/>\n";
    ct << "  <Default Extension=\"jpg\" ContentType=\"image/jpeg\"/>\n";
    ct << "  <Default Extension=\"gif\" ContentType=\"image/gif\"/>\n";
    ct << "  <Default Extension=\"bmp\" ContentType=\"image/bmp\"/>\n";
    ct << "  <Default Extension=\"webp\" ContentType=\"image/webp\"/>\n";
    ct << "  <Default Extension=\"tif\" ContentType=\"image/tiff\"/>\n";
    ct << "  <Default Extension=\"tiff\" ContentType=\"image/tiff\"/>\n";
    ct << "  <Default Extension=\"svg\" ContentType=\"image/svg+xml\"/>\n";
    ct << "  <Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/>\n";
    ct << "</Types>\n";
    if (!ct.good()) {
      cleanup_tmp();
      if (err) *err = L"写入 DOCX 临时文件 [Content_Types].xml 失败。";
      return false;
    }
  }

  // 4. Write _rels/.rels
  {
    std::ofstream rels(rels_dir + L"\\.rels", std::ios::binary);
    rels << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
    rels << "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n";
    rels << "  <Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"word/document.xml\"/>\n";
    rels << "</Relationships>\n";
    if (!rels.good()) {
      cleanup_tmp();
      if (err) *err = L"写入 DOCX 临时文件 _rels/.rels 失败。";
      return false;
    }
  }

  // 5. Write word/_rels/document.xml.rels
  {
    std::ofstream wrels(word_rels_dir + L"\\document.xml.rels", std::ios::binary);
    wrels << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
    wrels << "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n";
    for (const auto& im : images) {
      wrels << "  <Relationship Id=\"" << im.rel_id
            << "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/image\" Target=\"media/"
            << NarrowUtf8(im.media_filename) << "\"/>\n";
    }
    wrels << "</Relationships>\n";
    if (!wrels.good()) {
      cleanup_tmp();
      if (err) *err = L"写入 DOCX 临时文件 document.xml.rels 失败。";
      return false;
    }
  }

  // 6. Write word/document.xml
  {
    std::ofstream doc(word_dir + L"\\document.xml", std::ios::binary);
    doc << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
    doc << "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\" "
           "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\" "
           "xmlns:wp=\"http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing\" "
           "xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\" "
           "xmlns:pic=\"http://schemas.openxmlformats.org/drawingml/2006/picture\">\n";
    doc << "  <w:body>\n";

    // Document Title (Heading 1) if provided
    // Check if the first non-empty markdown line is already an H1 identical to clean_title.
    // If so, do not duplicate the top title.
    bool skip_top_title = clean_title.empty();
    if (!skip_top_title) {
      std::istringstream peek_stream(NarrowUtf8(md_text));
      std::string peek_line;
      while (std::getline(peek_stream, peek_line)) {
        while (!peek_line.empty() && (peek_line.back() == '\r' || peek_line.back() == '\n')) {
          peek_line.pop_back();
        }
        peek_line = DecodeHtmlEntities(peek_line);
        while (!peek_line.empty() && (peek_line.front() == ' ' || peek_line.front() == '\t')) peek_line.erase(peek_line.begin());
        while (!peek_line.empty() && (peek_line.back() == ' ' || peek_line.back() == '\t')) peek_line.pop_back();
        if (peek_line.empty()) continue;

        if (peek_line.rfind("# ", 0) == 0) {
          std::string h1 = peek_line.substr(2);
          while (!h1.empty() && (h1.front() == ' ' || h1.front() == '\t')) h1.erase(h1.begin());
          while (!h1.empty() && (h1.back() == ' ' || h1.back() == '\t')) h1.pop_back();
          std::wstring w_h1 = WidenUtf8(h1);
          if (_wcsicmp(w_h1.c_str(), clean_title.c_str()) == 0) {
            skip_top_title = true;
          }
        }
        break;
      }
    }

    if (!skip_top_title) {
      doc << "    <w:p><w:pPr><w:spacing w:before=\"240\" w:after=\"200\"/><w:jc w:val=\"left\"/></w:pPr>";
      doc << "<w:r><w:rPr><w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/><w:b/><w:bCs/><w:sz w:val=\"44\"/><w:szCs w:val=\"44\"/><w:color w:val=\"20242A\"/></w:rPr>";
      doc << "<w:t>" << XmlEscape(NarrowUtf8(clean_title)) << "</w:t></w:r></w:p>\n";
    }

    // Split markdown into lines
    std::istringstream stream(NarrowUtf8(md_text));
    std::string line;
    bool in_code_block = false;
    int doc_pr_id = 1;

    while (std::getline(stream, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
      }

      // Check code fence
      if (line.rfind("```", 0) == 0) {
        in_code_block = !in_code_block;
        continue;
      }

      if (in_code_block) {
        doc << "    <w:p><w:pPr><w:spacing w:before=\"0\" w:after=\"0\" w:line=\"240\" w:lineRule=\"auto\"/>";
        doc << "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"F6F8FA\"/>";
        doc << "<w:ind w:left=\"240\" w:right=\"240\"/></w:pPr>";
        doc << "<w:r><w:rPr><w:rFonts w:ascii=\"Consolas\" w:hAnsi=\"Consolas\" w:eastAsia=\"Microsoft YaHei\"/><w:sz w:val=\"19\"/><w:szCs w:val=\"19\"/><w:color w:val=\"24292E\"/></w:rPr>";
        doc << "<w:t xml:space=\"preserve\">" << XmlEscape(line) << "</w:t></w:r></w:p>\n";
        continue;
      }

      // Horizontal rule
      if (line == "---" || line == "***" || line == "___") {
        doc << "    <w:p><w:pPr><w:pBdr><w:bottom w:val=\"single\" w:sz=\"8\" w:space=\"1\" w:color=\"E1E4E8\"/></w:pBdr><w:spacing w:before=\"120\" w:after=\"120\"/></w:pPr></w:p>\n";
        continue;
      }

      // Empty line -> empty paragraph spacer
      if (line.empty()) {
        doc << "    <w:p><w:pPr><w:spacing w:after=\"120\"/></w:pPr></w:p>\n";
        continue;
      }

      // Decode HTML entities (e.g. &#x20;, &#32;, &nbsp;)
      line = DecodeHtmlEntities(line);

      // Headings
      if (line[0] == '#') {
        int lvl = 0;
        while (lvl < static_cast<int>(line.size()) && line[lvl] == '#') ++lvl;
        if (lvl < static_cast<int>(line.size()) && line[lvl] == ' ') {
          std::string htext = line.substr(lvl + 1);
          int sz = (lvl == 1) ? 36 : (lvl == 2) ? 30 : (lvl == 3) ? 26 : 22;
          int space_before = (lvl == 1) ? 240 : 180;
          int space_after = 120;
          doc << "    <w:p><w:pPr><w:spacing w:before=\"" << space_before << "\" w:after=\"" << space_after << "\"/>";
          if (lvl <= 2) {
            doc << "<w:pBdr><w:bottom w:val=\"single\" w:sz=\"4\" w:space=\"4\" w:color=\"EAECEF\"/></w:pBdr>";
          }
          doc << "</w:pPr>";
          doc << "<w:r><w:rPr><w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/><w:b/><w:bCs/><w:sz w:val=\"" << sz << "\"/><w:szCs w:val=\"" << sz << "\"/><w:color w:val=\"1A1F2C\"/></w:rPr>";
          doc << "<w:t>" << XmlEscape(htext) << "</w:t></w:r></w:p>\n";
          continue;
        }
      }

      // Blockquotes
      if (line[0] == '>') {
        std::string qtext = (line.size() > 1 && line[1] == ' ') ? line.substr(2) : line.substr(1);
        doc << "    <w:p><w:pPr><w:pBdr><w:left w:val=\"single\" w:sz=\"18\" w:space=\"8\" w:color=\"2F6FED\"/></w:pBdr><w:ind w:left=\"360\"/><w:spacing w:before=\"60\" w:after=\"60\"/></w:pPr>";
        auto runs = ParseInlineMarkdown(qtext);
        doc << RenderRunsToXml(runs);
        doc << "</w:p>\n";
        continue;
      }

      // 支持行内图片与单行多图：按顺序输出文字与图片，不丢失同行后续文字或其他图片
      if (line.find("![") != std::string::npos) {
        const std::wstring wline = WidenUtf8(line);
        bool emitted_any_img = false;
        size_t scan = 0;
        std::string para_xml;
        auto emit_img_run = [&](const ImgItem& im) -> std::string {
          long long emu_w = static_cast<long long>(im.width_px) * 9525LL;
          long long emu_h = static_cast<long long>(im.height_px) * 9525LL;
          constexpr long long kMaxEmuWidth = 5486400LL;
          if (emu_w > kMaxEmuWidth && emu_w > 0) {
            emu_h = emu_h * kMaxEmuWidth / emu_w;
            emu_w = kMaxEmuWidth;
          }
          if (emu_w <= 0) emu_w = 4000000;
          if (emu_h <= 0) emu_h = 2500000;
          const int cur_id = doc_pr_id++;
          std::ostringstream os;
          os << "<w:r><w:drawing><wp:inline distT=\"0\" distB=\"0\" distL=\"0\" distR=\"0\">"
             << "<wp:extent cx=\"" << emu_w << "\" cy=\"" << emu_h << "\"/>"
             << "<wp:docPr id=\"" << cur_id << "\" name=\"Picture " << cur_id << "\"/>"
             << "<a:graphic><a:graphicData uri=\"http://schemas.openxmlformats.org/drawingml/2006/picture\">"
             << "<pic:pic><pic:nvPicPr><pic:cNvPr id=\"0\" name=\"Picture\"/><pic:cNvPicPr/></pic:nvPicPr>"
             << "<pic:blipFill><a:blip r:embed=\"" << im.rel_id << "\"/><a:stretch><a:fillRect/></a:stretch></pic:blipFill>"
             << "<pic:spPr><a:xfrm><a:off x=\"0\" y=\"0\"/><a:ext cx=\"" << emu_w << "\" cy=\"" << emu_h << "\"/></a:xfrm>"
             << "<a:prstGeom prst=\"rect\"><a:avLst/></a:prstGeom></pic:spPr></pic:pic>"
             << "</a:graphicData></a:graphic></wp:inline></w:drawing></w:r>";
          return os.str();
        };
        bool has_text_alongside = false;
        while (scan < wline.size()) {
          const size_t hit = wline.find(L"![", scan);
          if (hit == std::wstring::npos) {
            const std::string tail = NarrowUtf8(wline.substr(scan));
            if (!tail.empty()) {
              has_text_alongside = true;
              para_xml += RenderRunsToXml(ParseInlineMarkdown(tail));
            }
            break;
          }
          std::wstring raw_target;
          const size_t next = ParseMarkdownImageAt(wline, hit, &raw_target);
          if (next == std::wstring::npos) {
            const std::string seg = NarrowUtf8(wline.substr(scan, hit + 2 - scan));
            has_text_alongside = true;
            para_xml += RenderRunsToXml(ParseInlineMarkdown(seg));
            scan = hit + 2;
            continue;
          }
          if (hit > scan) {
            const std::string before = NarrowUtf8(wline.substr(scan, hit - scan));
            if (!before.empty()) {
              has_text_alongside = true;
              para_xml += RenderRunsToXml(ParseInlineMarkdown(before));
            }
          }
          const std::wstring raw_w = ParseMarkdownImageSrc(raw_target);
          bool matched = false;
          for (const auto& im : images) {
            if (im.original_src == raw_w) {
              para_xml += emit_img_run(im);
              emitted_any_img = true;
              matched = true;
              break;
            }
          }
          if (!matched) {
            const std::string literal = NarrowUtf8(wline.substr(hit, next - hit));
            has_text_alongside = true;
            para_xml += RenderRunsToXml(ParseInlineMarkdown(literal));
          }
          scan = next;
        }
        if (emitted_any_img) {
          if (has_text_alongside) {
            doc << "    <w:p><w:pPr><w:spacing w:before=\"120\" w:after=\"120\" w:line=\"280\" w:lineRule=\"auto\"/></w:pPr>";
          } else {
            doc << "    <w:p><w:pPr><w:jc w:val=\"center\"/><w:spacing w:before=\"120\" w:after=\"120\"/></w:pPr>";
          }
          doc << para_xml << "</w:p>\n";
          continue;
        }
      }

      // Lists
      bool is_list = false;
      std::string lprefix;
      std::string ltext = line;
      if (line.rfind("- ", 0) == 0 || line.rfind("* ", 0) == 0 || line.rfind("+ ", 0) == 0) {
        is_list = true;
        lprefix = "• ";
        ltext = line.substr(2);
      } else {
        size_t dot = line.find(". ");
        if (dot != std::string::npos && dot > 0 && dot < 5) {
          bool all_digits = true;
          for (size_t d = 0; d < dot; ++d) {
            if (!isdigit(static_cast<unsigned char>(line[d]))) { all_digits = false; break; }
          }
          if (all_digits) {
            is_list = true;
            lprefix = line.substr(0, dot + 2);
            ltext = line.substr(dot + 2);
          }
        }
      }

      if (is_list) {
        doc << "    <w:p><w:pPr><w:ind w:left=\"480\" w:hanging=\"240\"/><w:spacing w:after=\"80\" w:line=\"280\" w:lineRule=\"auto\"/></w:pPr>";
        doc << "<w:r><w:rPr><w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/><w:b/></w:rPr><w:t xml:space=\"preserve\">"
            << XmlEscape(lprefix) << "</w:t></w:r>";
        auto runs = ParseInlineMarkdown(ltext);
        doc << RenderRunsToXml(runs);
        doc << "</w:p>\n";
        continue;
      }

      // Regular paragraph
      doc << "    <w:p><w:pPr><w:spacing w:after=\"120\" w:line=\"280\" w:lineRule=\"auto\"/></w:pPr>";
      auto runs = ParseInlineMarkdown(line);
      doc << RenderRunsToXml(runs);
      doc << "</w:p>\n";
    }

    // Page margin and geometry (A4 portrait)
    doc << "    <w:sectPr>\n";
    doc << "      <w:pgSz w:w=\"11906\" w:h=\"16838\"/>\n";
    doc << "      <w:pgMar w:top=\"1440\" w:right=\"1440\" w:bottom=\"1440\" w:left=\"1440\" w:header=\"720\" w:footer=\"720\" w:gutter=\"0\"/>\n";
    doc << "    </w:sectPr>\n";
    doc << "  </w:body>\n";
    doc << "</w:document>\n";
    if (!doc.good()) {
      cleanup_tmp();
      if (err) *err = L"写入 DOCX 临时文件 word/document.xml 失败。";
      return false;
    }
  }

  // 7. Repack directory into target .docx（不提前删除旧目标，靠最后 MoveFileExW 原子替换）
  // The packed zip lives inside the exclusive staging tree, not at a
  // predictable sibling path; tar archives explicit entries only and the
  // PowerShell fallback excludes this name.
  const std::wstring temp_zip = tmp_root + L"\\.pkg.zip";

  bool packed = false;

  // 7.1 Try Windows native tar.exe (fast, ~30ms, no PowerShell / Defender stalls)
  auto quote_win32_arg = [](const std::wstring& arg) -> std::wstring {
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : arg) {
      if (c == L'\\') {
        ++bs;
      } else if (c == L'"') {
        out.append(bs * 2 + 1, L'\\');
        out.push_back(L'"');
        bs = 0;
      } else {
        out.append(bs, L'\\');
        out.push_back(c);
        bs = 0;
      }
    }
    out.append(bs * 2, L'\\');
    out.push_back(L'"');
    return out;
  };
  wchar_t sys_dir[MAX_PATH] = {};
  GetSystemDirectoryW(sys_dir, MAX_PATH);
  std::wstring tar_exe = std::wstring(sys_dir) + L"\\tar.exe";
  if (GetFileAttributesW(tar_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
    std::wstring tar_cmd = quote_win32_arg(tar_exe) + L" -a -c -f " +
                           quote_win32_arg(temp_zip) + L" -C " +
                           quote_win32_arg(tmp_root) +
                           L" \"[Content_Types].xml\" \"_rels\" \"word\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(tar_exe.c_str(), tar_cmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      const DWORD wait_res = WaitForSingleObject(pi.hProcess, 10000);
      const bool finished = wait_res == WAIT_OBJECT_0;
      if (wait_res == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
      }
      // 超时被强杀的 tar 可能留下半个 zip；必须正常退出且退出码为 0 才接受产物。
      DWORD exit_code = 1;
      if (wait_res == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
      }
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);

      if (finished && exit_code == 0) {
        // Verify temp_zip exists, size > 0 and has PK\x03\x04 zip header
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(temp_zip.c_str(), GetFileExInfoStandard, &fad)) {
          const ULONGLONG sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
          if (sz >= 100) {
            HANDLE hFile = CreateFileW(temp_zip.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
              char magic[4] = {};
              DWORD read_bytes = 0;
              if (ReadFile(hFile, magic, 4, &read_bytes, nullptr) && read_bytes == 4) {
                if (magic[0] == 'P' && magic[1] == 'K' && magic[2] == 0x03 && magic[3] == 0x04) {
                  packed = true;
                }
              }
              CloseHandle(hFile);
            }
          }
        }
      }
    }
  }

  // 7.2 Fallback to PowerShell if tar.exe is unavailable or failed
  if (!packed) {
    DeleteFileW(temp_zip.c_str());
    auto ps_escape_sq = [](std::wstring s) {
      for (auto& c : s) if (c == L'/') c = L'\\';
      std::wstring out;
      out.reserve(s.size() + 4);
      for (wchar_t c : s) {
        if (c == L'\'') out += L"''";
        else out.push_back(c);
      }
      return out;
    };
    const std::wstring ps_src = ps_escape_sq(tmp_root);
    const std::wstring ps_dst = ps_escape_sq(temp_zip);
    // 使用 ZipArchive 显式写入 POSIX 正斜杠 '/' 条目名（OOXML/WPS 规范要求），
    // 并先将 $src 解析为完整长路径，避免 %TEMP% 8.3 短路径导致 Substring 截断损坏条目名。
    const std::wstring ps_script =
        L"Add-Type -AssemblyName System.IO.Compression; "
        L"Add-Type -AssemblyName System.IO.Compression.FileSystem; "
        L"$root=(Get-Item -LiteralPath '" + ps_src + L"').FullName.TrimEnd('\\'); "
        L"$dst='" + ps_dst + L"'; "
        L"$z=[IO.Compression.ZipFile]::Open($dst,[IO.Compression.ZipArchiveMode]::Create); "
        L"try { Get-ChildItem -LiteralPath $root -Recurse -File | "
        L"Where-Object { $_.Name -ne '.pkg.zip' } | ForEach-Object { "
        L"$rel=$_.FullName.Substring($root.Length+1).Replace('\\','/'); "
        L"[IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z,$_.FullName,$rel,[IO.Compression.CompressionLevel]::Optimal) | Out-Null "
        L"} } finally { $z.Dispose() }";
    auto b64_utf16le = [](const std::wstring& s) {
      static constexpr wchar_t kTbl[] =
          L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
      const auto* bytes = reinterpret_cast<const unsigned char*>(s.data());
      const size_t n = s.size() * sizeof(wchar_t);
      std::wstring out;
      out.reserve(((n + 2) / 3) * 4);
      for (size_t i = 0; i < n; i += 3) {
        const unsigned v0 = bytes[i];
        const unsigned v1 = (i + 1 < n) ? bytes[i + 1] : 0;
        const unsigned v2 = (i + 2 < n) ? bytes[i + 2] : 0;
        const unsigned triple = (v0 << 16) | (v1 << 8) | v2;
        out.push_back(kTbl[(triple >> 18) & 0x3F]);
        out.push_back(kTbl[(triple >> 12) & 0x3F]);
        out.push_back((i + 1 < n) ? kTbl[(triple >> 6) & 0x3F] : L'=');
        out.push_back((i + 2 < n) ? kTbl[triple & 0x3F] : L'=');
      }
      return out;
    };
    const std::wstring ps_exe =
        std::wstring(sys_dir) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::wstring cmd = L"\"" + ps_exe +
                       L"\" -NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand " +
                       b64_utf16le(ps_script);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      const DWORD wait_res = WaitForSingleObject(pi.hProcess, 15000);
      const bool finished = wait_res == WAIT_OBJECT_0;
      if (wait_res == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
      }
      DWORD exit_code = 1;
      if (wait_res == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
      }
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
      // 与 tar 分支一致：强杀或非零退出码都可能留下截断的 zip；
      // 接受前同样验证存在、大小和 PK\x03\x04 头。
      if (finished && exit_code == 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(temp_zip.c_str(), GetFileExInfoStandard, &fad)) {
          const ULONGLONG sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
          if (sz >= 100) {
            HANDLE hFile = CreateFileW(temp_zip.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
              char magic[4] = {};
              DWORD read_bytes = 0;
              if (ReadFile(hFile, magic, 4, &read_bytes, nullptr) && read_bytes == 4) {
                if (magic[0] == 'P' && magic[1] == 'K' && magic[2] == 0x03 && magic[3] == 0x04) {
                  packed = true;
                }
              }
              CloseHandle(hFile);
            }
          }
        }
      }
    }
  }

  if (!packed || GetFileAttributesW(temp_zip.c_str()) == INVALID_FILE_ATTRIBUTES) {
    cleanup_tmp();
    if (err) *err = L"无法完成 DOCX 压缩打包。";
    return false;
  }

  // Move or copy temp_zip to dst_docx_path, then clean the staging tree
  // (which contains temp_zip until the move). Wrap dst with LongPathForWin32
  // so deep export paths (>=260 chars) succeed without LongPathsEnabled.
  const std::wstring dst_long = LongPathForWin32(dst_docx_path);
  if (!MoveFileExW(temp_zip.c_str(), dst_long.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
    if (!CopyFileW(temp_zip.c_str(), dst_long.c_str(), FALSE)) {
      cleanup_tmp();
      if (err) *err = L"无法将打包文件写入目标 DOCX 路径。";
      return false;
    }
  }
  cleanup_tmp();

  // Validate output file
  const DWORD attr = GetFileAttributesW(dst_long.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
    if (err) *err = L"DOCX 导出文件生成失败。";
    return false;
  }
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (GetFileAttributesExW(dst_long.c_str(), GetFileExInfoStandard, &fad)) {
    const ULONGLONG sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (sz == 0) {
      if (err) *err = L"导出的 DOCX 文件为空。";
      DeleteFileW(dst_long.c_str());
      return false;
    }
  }

  return true;
}
