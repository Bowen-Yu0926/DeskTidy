#pragma once

// Organize filename-rule matching boundary (AUDIT2/3 P2 规则匹配边界误整理).
//
// Header-only pure logic so it is unit-testable headless (test_store_guard).
// Callers pre-fold name and pattern to lowercase.
//
// Semantics:
//  - A pattern containing glob metacharacters (* ? [) matches ONLY as a
//    fnmatch glob. The old code also substring-searched the literal pattern,
//    which could never be what the user meant.
//  - A plain pattern matches as a substring, but an ASCII letter/digit at
//    either edge of the pattern must sit on a token boundary: the adjacent
//    filename character (if any) must not be an ASCII letter/digit. This
//    stops a short pattern like "a" from matching nearly every file
//    ("cat.txt", "data.bin") while still matching "a.txt" / "my a file".
//    Users who want true substring behaviour write an explicit glob
//    ("*a*", "*setup*").
//  - Non-ASCII (e.g. CJK) pattern edges keep plain substring behaviour:
//    CJK filenames have no word boundaries to anchor on, and "报告" must
//    still match "季度报告.pdf".
//  - Punctuation edges (".pdf", "_backup", "v2-") need no boundary on that
//    side; the punctuation itself is the anchor.

#include <string>

namespace rule_match {

// Case-sensitive fnmatch: *, ? and [...] classes incl. ranges and negation.
// Iterative star-backtracking, no exponential recursion on multi-'*'.
inline bool Fnmatch(const wchar_t* t, const wchar_t* p) {
  const wchar_t* star_p = nullptr;
  const wchar_t* star_t = nullptr;
  while (*t) {
    if (*p == L'*') {
      while (*p == L'*') {
        ++p;
      }
      if (!*p) {
        return true;
      }
      star_p = p;
      star_t = t;
      continue;
    }
    if (*p == L'?') {
      ++t;
      ++p;
      continue;
    }
    if (*p == L'[') {
      const wchar_t* q = p + 1;
      bool negate = false;
      if (*q == L'!' || *q == L'^') {
        negate = true;
        ++q;
      }
      bool matched = false;
      const wchar_t c = *t;
      if (*q == L']') {  // leading ']' is a literal
        if (c == L']') {
          matched = true;
        }
        ++q;
      }
      while (*q && *q != L']') {
        if (q[1] == L'-' && q[2] && q[2] != L']') {
          if (c >= *q && c <= q[2]) {
            matched = true;
          }
          q += 3;
        } else {
          if (*q == c) {
            matched = true;
          }
          ++q;
        }
      }
      if (*q != L']') {
        return false;  // unterminated class
      }
      if (matched != negate) {
        p = q + 1;
        ++t;
        continue;
      }
    } else if (*p == *t) {
      ++t;
      ++p;
      continue;
    }
    if (star_p) {
      p = star_p;
      t = ++star_t;
      continue;
    }
    return false;
  }
  while (*p == L'*') {
    ++p;
  }
  return *p == L'\0';
}

inline bool IsAsciiAlnum(wchar_t c) {
  return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
         (c >= L'0' && c <= L'9');
}

inline bool HasGlobMeta(const std::wstring& pat) {
  return pat.find_first_of(L"*?[") != std::wstring::npos;
}

// lower_name / pat must already be case-folded by the caller.
inline bool NameMatches(const std::wstring& lower_name,
                        const std::wstring& pat) {
  if (pat.empty() || lower_name.empty()) {
    return false;
  }
  if (HasGlobMeta(pat)) {
    return Fnmatch(lower_name.c_str(), pat.c_str());
  }
  const bool left_anchor = IsAsciiAlnum(pat.front());
  const bool right_anchor = IsAsciiAlnum(pat.back());
  size_t pos = 0;
  while ((pos = lower_name.find(pat, pos)) != std::wstring::npos) {
    const size_t end = pos + pat.size();
    const bool left_ok =
        !left_anchor || pos == 0 || !IsAsciiAlnum(lower_name[pos - 1]);
    const bool right_ok = !right_anchor || end >= lower_name.size() ||
                          !IsAsciiAlnum(lower_name[end]);
    if (left_ok && right_ok) {
      return true;
    }
    ++pos;
  }
  return false;
}

}  // namespace rule_match
