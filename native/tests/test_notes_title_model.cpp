// DeskNote title model (AUDIT2/3 标题强插/清空复活/## 降级/源码往返).
// Header-only pure logic in notes_title_model.h, no Win32 — also runs on
// Linux: g++ -std=c++17 -I native/src native/tests/test_notes_title_model.cpp
#include "notes_title_model.h"

#include <cstdio>
#include <string>

namespace {
int g_failures = 0;

std::string Narrow(const std::wstring& w) {
  std::string s;
  for (wchar_t c : w) {
    s.push_back(c >= 32 && c < 127 ? static_cast<char>(c) : '?');
  }
  return s;
}

void ExpectEq(const char* name, const std::wstring& got,
              const std::wstring& want) {
  if (got != want) {
    ++g_failures;
    std::printf("FAIL %s: got [%s] want [%s]\n", name, Narrow(got).c_str(),
                Narrow(want).c_str());
  }
}

void ExpectTrue(const char* name, bool cond) {
  if (!cond) {
    ++g_failures;
    std::printf("FAIL %s\n", name);
  }
}

using titlemodel::ComposeWithNativeTitle;
using titlemodel::JoinMarkdownTitleBody;
using titlemodel::SplitMarkdownTitleBody;
}  // namespace

int main() {
  // 无 H1 保存：正文原样，不强插 "# 文件名"。
  ExpectEq("no-h1 compose", ComposeWithNativeTitle(L"hello\n\nworld\n", L""),
           L"hello\n\nworld\n");
  {
    const auto p = SplitMarkdownTitleBody(L"hello\n");
    ExpectTrue("no-h1 emit false", !p.emit_title_line && p.title.empty());
  }
  // #tag 不是标题。
  ExpectEq("hashtag not title", ComposeWithNativeTitle(L"#tag\nbody\n", L""),
           L"#tag\nbody\n");

  // 有 H1：标题往返不变。
  ExpectEq("h1 roundtrip",
           ComposeWithNativeTitle(L"# Title\n\nbody\n", L"Title"),
           L"# Title\n\nbody\n");
  // ## 首标题保级，不降级 #（含正文-only staging 时靠 fallback level）。
  ExpectEq("h2 keeps level",
           ComposeWithNativeTitle(L"## Title\n\nbody\n", L"Title"),
           L"## Title\n\nbody\n");
  ExpectEq("h2 fallback level",
           ComposeWithNativeTitle(L"body\n", L"Title", /*fallback_level=*/2),
           L"## Title\n\nbody\n");
  {
    const auto p = SplitMarkdownTitleBody(L"### Deep\n\nx\n");
    ExpectTrue("h3 level", p.emit_title_line && p.title_level == 3 &&
                               p.title == L"Deep");
  }
  // 裸 # / ## 行是空标题行（与 JS 口径一致）；清空标题后不复活。
  {
    const auto p = SplitMarkdownTitleBody(L"#\n\nbody\n");
    ExpectTrue("bare hash", p.emit_title_line && p.title.empty());
  }
  // 裸种子标题与空标题框一致：未编辑 compose 原样返回（身份恒等），
  // 不再在保存时悄悄删掉种子行；显式清空走标题变更路径（见下）。
  ExpectEq("seed identity", ComposeWithNativeTitle(L"# \n\nbody\n", L""),
           L"# \n\nbody\n");

  // 清空标题（正文保留）：标题行消失，即使输入仍带旧标题行。
  ExpectEq("clear title only",
           ComposeWithNativeTitle(L"# Old\n\nbody\n", L""), L"body\n");
  // 清空文档：写空；重开（对空串再 compose）仍空，不复活。
  ExpectEq("clear all", ComposeWithNativeTitle(L"# Old\n\nbody\n", L""),
           L"body\n");  // body still there in this input
  ExpectEq("clear all empty body", JoinMarkdownTitleBody(L"", L"", true), L"");
  ExpectEq("clear all whitespace", JoinMarkdownTitleBody(L"", L"\n\n", true),
           L"");
  ExpectEq("reopen cleared", ComposeWithNativeTitle(L"", L""), L"");
  // Join 口径不变：标题+正文全空 compose 为空（清空保存的落盘形态）。
  ExpectEq("seed cleared join", JoinMarkdownTitleBody(L"", L"", true), L"");

  // 用户在空标题框键入：产生 H1。
  ExpectEq("type new title", ComposeWithNativeTitle(L"body\n", L"New"),
           L"# New\n\nbody\n");

  // frontmatter：标题在其后；无标题时 fm+正文原样；全清保留 fm。
  const std::wstring fm_doc = L"---\ntitle: x\n---\n\n# Head\n\nbody\n";
  // 身份恒等：fm 后空行保留，未编辑保存字节不变。
  ExpectEq("fm + h1 roundtrip", ComposeWithNativeTitle(fm_doc, L"Head"),
           fm_doc);
  ExpectEq("fm no title verbatim",
           ComposeWithNativeTitle(L"---\ntitle: x\n---\n\nbody\n", L""),
           L"---\ntitle: x\n---\n\nbody\n");
  ExpectEq("fm only after clear",
           JoinMarkdownTitleBody(L"", L"---\ntitle: x\n---\n\n", true),
           L"---\ntitle: x\n---\n");
  // --- 分隔线 + 正文不是 frontmatter，后面的 # 不是文档标题。
  {
    const auto p = SplitMarkdownTitleBody(L"---\n\nprose\n\n---\n\n# Head\n");
    ExpectTrue("thematic break not fm", !p.emit_title_line);
  }

  // 源码往返不变：split 出正文（源码面内容），未编辑 join 回去字节一致；
  // 正文格式（列表标记/空行/HTML）不被重序列化改写。
  const std::wstring doc =
      L"## Title\n\n- a\n* b\n\n\n<div>\n  raw\n</div>\n\n1) one\n2) two\n";
  {
    const auto p = SplitMarkdownTitleBody(doc);
    ExpectEq("source body verbatim", p.body,
             L"- a\n* b\n\n\n<div>\n  raw\n</div>\n\n1) one\n2) two\n");
    ExpectEq("source roundtrip bytes",
             JoinMarkdownTitleBody(p.title, p.body, p.emit_title_line,
                                   p.title_level),
             doc);
    // 二次往返稳定（幂等）。
    const auto p2 = SplitMarkdownTitleBody(
        JoinMarkdownTitleBody(p.title, p.body, true, p.title_level));
    ExpectEq("source roundtrip idempotent",
             JoinMarkdownTitleBody(p2.title, p2.body, true, p2.title_level),
             doc);
  }
  // 无标题文档源码往返字节一致（含首部空行）。
  ExpectEq("body-only roundtrip",
           ComposeWithNativeTitle(L"\n\n- a\n\ntext\n", L""),
           L"\n\n- a\n\ntext\n");
  // CRLF 正文在无标题时原样保留。
  ExpectEq("crlf body verbatim",
           ComposeWithNativeTitle(L"line1\r\nline2\r\n", L""),
           L"line1\r\nline2\r\n");

  // 闭合 ATX 序列与多余空格：标题框显示规范化文本，但未编辑 compose
  // 身份恒等，原文（含闭合 # 与多余空行）字节不变——全文档源码面与
  // 落盘一致。真改标题才重写标题行。
  {
    const auto p = SplitMarkdownTitleBody(L"#  Title  ##\n\nbody\n");
    ExpectEq("closing hashes trimmed", p.title, L"Title");
  }
  ExpectEq("closing hashes identity",
           ComposeWithNativeTitle(L"#  Title  ##\n\n\n\nbody\n", L"Title"),
           L"#  Title  ##\n\n\n\nbody\n");
  ExpectEq("crlf title identity",
           ComposeWithNativeTitle(L"## Title\r\n\r\nbody\r\n", L"Title"),
           L"## Title\r\n\r\nbody\r\n");
  ExpectEq("title change rewrites head only",
           ComposeWithNativeTitle(L"## Old ##\n\n\nbody\n", L"New"),
           L"## New\n\nbody\n");
  // 在线云 title 对齐不变：无标题行 + 非空标题框仍插入（云策略）。
  ExpectEq("online title insert",
           ComposeWithNativeTitle(L"---\na: 1\n---\n\nbody\n", L"Cloud"),
           L"---\na: 1\n---\n# Cloud\n\nbody\n");
  // 源码面改标题后宿主标题框同步为新标题：compose 身份恒等，不还原。
  ExpectEq("source title edit identity",
           ComposeWithNativeTitle(L"# Edited in source\n\nbody\n",
                                  L"Edited in source"),
           L"# Edited in source\n\nbody\n");
  // 标题中的 # 不是闭合序列时保留。
  {
    const auto p = SplitMarkdownTitleBody(L"# C# notes\n\nbody\n");
    ExpectEq("hash in title kept", p.title, L"C# notes");
  }

  if (g_failures == 0) {
    std::printf("test_notes_title_model: all passed\n");
    return 0;
  }
  std::printf("test_notes_title_model: %d failure(s)\n", g_failures);
  return 1;
}
