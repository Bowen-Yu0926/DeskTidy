#pragma once

// Header-only guards for DeskNote find/replace (AUDIT2/3 查找截断/正则守卫).
// Pure logic, headless-testable on any platform. The native std::wregex and
// the source-view JS RegExp both run synchronously with no timeout, so the
// only defence against a catastrophic pattern is refusing it up front, and
// the only defence against silent truncation is an explicit length limit
// that the dialog reports instead of quietly searching for a prefix.

#include <cstddef>
#include <string>

namespace findguard {

// Find/replace input cap (chars). The dialog buffers are sized to this + 1;
// anything longer is rejected with a status message, never truncated — a
// truncated needle silently widens replace-all's blast radius.
constexpr size_t kMaxFindChars = 1023;
// Regex patterns get a tighter cap: legitimate note-search patterns are
// short, and compile+backtrack cost grows with pattern size.
constexpr size_t kMaxRegexChars = 512;
// Regex search refuses documents above this size (chars). Literal search
// has no such cap. 2M chars is far beyond a normal note.
constexpr size_t kMaxRegexHaystackChars = 2'000'000;

// Word character for whole-word matching. \b in both std::wregex (ECMAScript
// mode) and JS RegExp only knows ASCII word chars, so whole-word search for
// Chinese text never matched (AUDIT2 全词中文失效). Treat CJK ideographs as
// word chars too, matching the literal replace-all path's definition.
inline bool IsWordChar(wchar_t c) {
  return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') ||
         (c >= L'a' && c <= L'z') || c == L'_' ||
         (c >= 0x3400 && c <= 0x9FFF) ||  // CJK unified ideographs
         (c >= 0xF900 && c <= 0xFAFF);    // CJK compatibility ideographs
}

// True when [start, end) in hay sits on whole-word boundaries.
inline bool WholeWordBoundariesOk(const std::wstring& hay, size_t start,
                                  size_t end) {
  if (start > hay.size() || end > hay.size() || end < start) {
    return false;
  }
  if (start > 0 && IsWordChar(hay[start - 1])) {
    return false;
  }
  if (end < hay.size() && IsWordChar(hay[end])) {
    return false;
  }
  return true;
}

// Heuristic catastrophic-backtracking detector. This is not a proof — it
// refuses the classic shapes that hang a backtracking engine on note-sized
// text:
//   * a quantified group whose body contains a quantifier: (a+)+, (.*)*,
//     (\w+\s?)*, (a*)+ ...
//   * a quantified group whose body is an alternation: (a|aa)+, (a|a)* ...
//     (branches can repartition the same input exponentially many ways)
// Escaped chars and character classes are skipped so [(+)]+ stays legal.
// A group quantified with a bounded {n} / {n,m} (no open end) is allowed:
// backtracking stays polynomial in the bound the user wrote.
inline bool RegexLooksCatastrophic(const std::wstring& pat) {
  struct Group {
    bool has_quantifier = false;   // body contains + * or {n,}
    bool has_alternation = false;  // body contains top-level |
  };
  // Fixed stack: patterns are capped at kMaxRegexChars, nesting beyond this
  // is refused by the caller-visible result (treat as catastrophic).
  Group stack[64];
  size_t depth = 0;
  bool in_class = false;
  auto mark_quantifier = [&]() {
    if (depth > 0) {
      stack[depth - 1].has_quantifier = true;
    }
  };
  for (size_t i = 0; i < pat.size(); ++i) {
    const wchar_t c = pat[i];
    if (c == L'\\') {
      ++i;  // skip escaped char
      continue;
    }
    if (in_class) {
      if (c == L']') {
        in_class = false;
      }
      continue;
    }
    if (c == L'[') {
      in_class = true;
      continue;
    }
    if (c == L'(') {
      if (depth >= 64) {
        return true;
      }
      stack[depth++] = Group{};
      // (?: (?= (?! (?<name> — the '?' after '(' is group syntax, not a
      // quantifier on the body.
      if (i + 1 < pat.size() && pat[i + 1] == L'?') {
        ++i;
      }
      continue;
    }
    if (c == L'|') {
      if (depth > 0) {
        stack[depth - 1].has_alternation = true;
      }
      continue;
    }
    if (c == L')') {
      if (depth == 0) {
        continue;  // unbalanced: regex compiler will reject it
      }
      const Group g = stack[--depth];
      // Is the group itself quantified with an open-ended quantifier?
      bool open_quantified = false;
      if (i + 1 < pat.size()) {
        const wchar_t q = pat[i + 1];
        if (q == L'+' || q == L'*') {
          open_quantified = true;
        } else if (q == L'{') {
          // {n,} is open-ended; {n} and {n,m} are bounded.
          const size_t close = pat.find(L'}', i + 2);
          if (close != std::wstring::npos) {
            const std::wstring body = pat.substr(i + 2, close - (i + 2));
            if (!body.empty() && body.back() == L',') {
              open_quantified = true;
            }
          }
        }
      }
      if (open_quantified && (g.has_quantifier || g.has_alternation)) {
        return true;
      }
      // The closed group is an atom in its parent; if it carries any
      // quantifier the parent body now contains one.
      if (open_quantified || g.has_quantifier) {
        mark_quantifier();
      }
      continue;
    }
    if (c == L'+' || c == L'*' || c == L'?') {
      mark_quantifier();
      continue;
    }
    if (c == L'{') {
      const size_t close = pat.find(L'}', i + 1);
      if (close != std::wstring::npos && close > i + 1) {
        const std::wstring body = pat.substr(i + 1, close - (i + 1));
        bool numeric = true;
        for (wchar_t b : body) {
          if (!((b >= L'0' && b <= L'9') || b == L',')) {
            numeric = false;
            break;
          }
        }
        if (numeric) {
          // Only open-ended {n,} makes the enclosing group dangerous;
          // (\d{4}-\d{2})+ is fine.
          if (body.back() == L',') {
            mark_quantifier();
          }
          i = close;
        }
      }
      continue;
    }
  }
  return false;
}

// One-call verdict for a user regex against a haystack size. Returns nullptr
// when the search may proceed, else a short reason for the status line.
inline const wchar_t* RegexGuardReason(const std::wstring& pat,
                                       size_t haystack_chars) {
  if (pat.size() > kMaxRegexChars) {
    return L"正则表达式过长，已拒绝执行";
  }
  if (haystack_chars > kMaxRegexHaystackChars) {
    return L"文档过大，正则查找已拒绝（可改用普通查找）";
  }
  if (RegexLooksCatastrophic(pat)) {
    return L"正则可能导致灾难性回溯，已拒绝执行";
  }
  return nullptr;
}

}  // namespace findguard
