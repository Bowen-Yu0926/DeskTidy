#pragma once

// DeskNote title model (AUDIT2/3 标题强插/清空复活/## 降级).
// Header-only pure logic, headless-testable on any platform; mirrors
// splitTitleBody/joinTitleBody in assets/md_preview/wysiwyg_native.html.
//
// Model: the native title field holds ONLY the document's leading ATX
// heading text. A body-only document has an empty title field (the tab /
// sidebar display name falls back to the filename elsewhere and is never
// written into the document). Join therefore emits a heading line only
// when the title text is non-empty; clearing the title deletes the line,
// and clearing title+body composes to "" (frontmatter-only keeps the
// frontmatter), so a cleared note stays cleared across save/reopen.

#include <string>

namespace titlemodel {

struct Parts {
  std::wstring title;
  std::wstring body;  // frontmatter prefix (if any) + body, verbatim
  bool emit_title_line = false;  // document had a leading ATX heading line
  int title_level = 1;           // ATX level of that heading (1-6)
};

inline std::wstring TrimWs(std::wstring s) {
  while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' ||
                        s.front() == L'\r' || s.front() == L'\n')) {
    s.erase(s.begin());
  }
  while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' ||
                        s.back() == L'\r' || s.back() == L'\n')) {
    s.pop_back();
  }
  return s;
}

inline bool IsWhitespaceOnly(const std::wstring& s) {
  for (wchar_t c : s) {
    if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n' &&
        c != L'\xFEFF') {
      return false;
    }
  }
  return true;
}

namespace detail {

// YAML-looking frontmatter line, same acceptance as the JS splitTitleBody:
// blank, comment, `key:`, `- item`, or indented continuation. A leading
// `---` thematic break followed by prose is NOT frontmatter.
inline bool LooksLikeYamlLine(const std::wstring& ln) {
  if (TrimWs(ln).empty()) {
    return true;
  }
  if (ln[0] == L' ' || ln[0] == L'\t') {
    return true;  // indented continuation / list item
  }
  if (ln[0] == L'#') {
    return true;  // comment
  }
  if (ln.size() >= 2 && ln[0] == L'-' && (ln[1] == L' ' || ln[1] == L'\t')) {
    return true;
  }
  size_t i = 0;
  while (i < ln.size() &&
         ((ln[i] >= L'A' && ln[i] <= L'Z') || (ln[i] >= L'a' && ln[i] <= L'z') ||
          (ln[i] >= L'0' && ln[i] <= L'9') || ln[i] == L'_' || ln[i] == L'.' ||
          ln[i] == L'-')) {
    ++i;
  }
  if (i == 0) {
    return false;
  }
  while (i < ln.size() && (ln[i] == L' ' || ln[i] == L'\t')) {
    ++i;
  }
  return i < ln.size() && ln[i] == L':';
}

// If `raw` starts with YAML frontmatter at `start`, return its length
// (including the closing `---` line and its newline); otherwise 0.
inline size_t FrontMatterLength(const std::wstring& raw, size_t start = 0) {
  size_t pos = start;
  auto read_line = [&](std::wstring* out, size_t* next) -> bool {
    if (pos >= raw.size()) {
      return false;
    }
    const size_t start = pos;
    while (pos < raw.size() && raw[pos] != L'\n') {
      ++pos;
    }
    *out = raw.substr(start, pos - start);
    if (!out->empty() && out->back() == L'\r') {
      out->pop_back();
    }
    if (pos < raw.size()) {
      ++pos;  // consume \n
    }
    *next = pos;
    return true;
  };
  std::wstring line;
  size_t next = 0;
  if (!read_line(&line, &next) || line != L"---") {
    return 0;
  }
  bool any_line = false;
  while (read_line(&line, &next)) {
    if (line == L"---") {
      return any_line ? next : 0;
    }
    if (!LooksLikeYamlLine(line)) {
      return 0;
    }
    any_line = true;
  }
  return 0;  // no closing fence
}

}  // namespace detail

// Split leading ATX heading <-> title / body. The heading must be the very
// first line after optional frontmatter (blank lines before it make it a
// body heading, not the document title — same as the JS side).
inline Parts SplitMarkdownTitleBody(const std::wstring& md_in) {
  Parts out;
  std::wstring raw = md_in;
  if (!raw.empty() && raw[0] == L'\xFEFF') {
    raw.erase(raw.begin());
  }
  std::wstring prefix;
  size_t scan = 0;  // heading scan offset (blank lines after frontmatter)
  if (const size_t fm = detail::FrontMatterLength(raw)) {
    prefix = raw.substr(0, fm);
    raw = raw.substr(fm);
    while (scan < raw.size() && (raw[scan] == L'\n' || raw[scan] == L'\r')) {
      ++scan;
    }
  }
  size_t i = scan;
  while (i < raw.size() && raw[i] == L'#') {
    ++i;
  }
  i -= scan;  // hash count
  // `# title`, `#\ttitle`, and bare `#` / `##` lines are headings (JS
  // parity); `#tag` is not.
  const size_t after_hashes = scan + i;
  const bool heading =
      i >= 1 && i <= 6 &&
      (after_hashes == raw.size() || raw[after_hashes] == L' ' ||
       raw[after_hashes] == L'\t' || raw[after_hashes] == L'\r' ||
       raw[after_hashes] == L'\n');
  if (!heading) {
    out.emit_title_line = false;
    out.title.clear();
    out.body = prefix + raw;  // verbatim, incl. blank lines after fm
    return out;
  }
  const size_t line_end = raw.find_first_of(L"\r\n", after_hashes);
  std::wstring title_line;
  std::wstring rest;
  if (line_end == std::wstring::npos) {
    title_line = raw.substr(after_hashes);
  } else {
    title_line = raw.substr(after_hashes, line_end - after_hashes);
    rest = raw.substr(line_end);
    while (!rest.empty() && (rest[0] == L'\n' || rest[0] == L'\r')) {
      rest.erase(rest.begin());
    }
  }
  title_line = TrimWs(title_line);
  // Trim a closing ATX sequence ("title ###").
  if (!title_line.empty() && title_line.back() == L'#') {
    size_t j = title_line.size();
    while (j > 0 && title_line[j - 1] == L'#') {
      --j;
    }
    if (j == 0 || title_line[j - 1] == L' ' || title_line[j - 1] == L'\t') {
      title_line = TrimWs(title_line.substr(0, j));
    }
  }
  out.emit_title_line = true;
  out.title_level = static_cast<int>(i);
  out.title = title_line;
  out.body = prefix + rest;
  return out;
}

// Join title + body. An empty title never emits a heading line (no forced
// "# filename", no "# \n\n" seed): the body is returned verbatim. The
// `emit_title_line` parameter is retained for call-site compatibility but
// no longer forces an empty heading; a non-empty title emits at
// `title_level` (clamped 1-6), after any frontmatter in the body.
inline std::wstring JoinMarkdownTitleBody(const std::wstring& title,
                                          const std::wstring& body,
                                          bool /*emit_title_line*/,
                                          int title_level = 1) {
  std::wstring t = TrimWs(title);
  for (auto& ch : t) {
    if (ch == L'\r' || ch == L'\n') {
      ch = L' ';
    }
  }
  if (t.empty()) {
    // Cleared document: title+body empty (or whitespace) composes to "",
    // frontmatter-only keeps just the frontmatter. Otherwise the body —
    // including any frontmatter prefix — is returned byte-for-byte.
    if (IsWhitespaceOnly(body)) {
      return L"";
    }
    if (const size_t fm = detail::FrontMatterLength(body)) {
      if (IsWhitespaceOnly(body.substr(fm))) {
        return body.substr(0, fm);
      }
    }
    return body;
  }
  std::wstring b = body;
  while (!b.empty() && (b[0] == L'\n' || b[0] == L'\r')) {
    b.erase(b.begin());
  }
  const int level = title_level < 1 ? 1 : (title_level > 6 ? 6 : title_level);
  const std::wstring hashes(static_cast<size_t>(level), L'#');
  // Keep YAML frontmatter at the very top (never place "# Title" above it).
  if (const size_t fm = detail::FrontMatterLength(b)) {
    std::wstring head = b.substr(0, fm);
    if (head.empty() || head.back() != L'\n') {
      head.push_back(L'\n');
    }
    std::wstring rest = b.substr(fm);
    while (!rest.empty() && (rest[0] == L'\n' || rest[0] == L'\r')) {
      rest.erase(rest.begin());
    }
    return head + hashes + L" " + t + L"\n\n" + rest;
  }
  return hashes + L" " + t + L"\n\n" + b;
}

namespace detail {

// Head-only title scan for ComposeWithNativeTitle's identity fast path:
// reads frontmatter + the first heading line without copying the body
// (SplitMarkdownTitleBody copies the whole document twice, which the
// title-sync timer and every save paid on large notes). Mirrors the
// Split acceptance rules exactly: optional YAML frontmatter, blank lines
// after it, then an ATX heading as the first line.
inline bool ScanTitleHead(const std::wstring& md, std::wstring* title_out,
                          bool* emit_out) {
  size_t pos = 0;
  if (!md.empty() && md[0] == L'\xFEFF') {
    pos = 1;
  }
  if (const size_t fm_end = FrontMatterLength(md, pos)) {
    pos = fm_end;
    while (pos < md.size() && (md[pos] == L'\n' || md[pos] == L'\r')) {
      ++pos;
    }
  }
  size_t i = pos;
  while (i < md.size() && md[i] == L'#') {
    ++i;
  }
  const size_t hashes = i - pos;
  const bool heading =
      hashes >= 1 && hashes <= 6 &&
      (i == md.size() || md[i] == L' ' || md[i] == L'\t' || md[i] == L'\r' ||
       md[i] == L'\n');
  *emit_out = heading;
  title_out->clear();
  if (!heading) {
    return true;
  }
  size_t line_end = md.find_first_of(L"\r\n", i);
  if (line_end == std::wstring::npos) {
    line_end = md.size();
  }
  std::wstring title_line = TrimWs(md.substr(i, line_end - i));
  if (!title_line.empty() && title_line.back() == L'#') {
    size_t j = title_line.size();
    while (j > 0 && title_line[j - 1] == L'#') {
      --j;
    }
    if (j == 0 || title_line[j - 1] == L' ' || title_line[j - 1] == L'\t') {
      title_line = TrimWs(title_line.substr(0, j));
    }
  }
  *title_out = title_line;
  return true;
}

}  // namespace detail

// Compose the on-disk markdown from a body-or-full markdown string and the
// native title field text. The title field is authoritative: a cleared
// title removes the heading line even if `body_or_full` still carries it.
//
// Identity rule (full-document source view): when the native title already
// matches the document's own heading (or both are absent), the input is
// returned byte-for-byte — heading spacing/closing hashes, blank lines
// after frontmatter or the title, and CRLF line endings survive an
// unedited open→save and a source↔visual round-trip. Only a real title
// change (typed/cleared in the title field, or the online cloud-title
// alignment inserting into a heading-less body) rewrites the head.
inline std::wstring ComposeWithNativeTitle(const std::wstring& body_or_full,
                                           const std::wstring& native_title,
                                           int fallback_level = 1) {
  std::wstring doc_title;
  bool emit = false;
  detail::ScanTitleHead(body_or_full, &doc_title, &emit);
  std::wstring native = TrimWs(native_title);
  for (auto& ch : native) {
    if (ch == L'\r' || ch == L'\n') {
      ch = L' ';
    }
  }
  native = TrimWs(native);
  if (emit && native == doc_title) {
    return body_or_full;
  }
  if (!emit && native.empty()) {
    return body_or_full;
  }
  const Parts parts = SplitMarkdownTitleBody(body_or_full);
  const int level = parts.emit_title_line ? parts.title_level : fallback_level;
  return JoinMarkdownTitleBody(native_title, parts.body,
                               /*emit_title_line=*/false, level);
}

}  // namespace titlemodel
