# -*- coding: utf-8 -*-
"""QA-DN-SRC-001: 页内源码视图（同一文档双视图）的命令与查找替换契约。"""

from __future__ import annotations

import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HTML = ROOT / "native" / "assets" / "md_preview" / "wysiwyg_native.html"


def _source_chunk() -> str:
    s = HTML.read_text(encoding="utf-8", errors="ignore")
    start = s.find("  function sourceLineRange(ta, pos) {")
    end = s.find("  window.__desknoteWysiwygGet = function () {")
    assert start > 0 and end > start
    return s[start:end]


def test_source_view_commands_and_find_replace():
    chunk = _source_chunk()
    preamble = r"""
var window = globalThis;
var sourceMode = true;
var post = function(){};
var Event = function(){};
var getComputedStyle = function(){ return { lineHeight: '20px' }; };
var ta = { value: '', selectionStart: 0, selectionEnd: 0, clientHeight: 300,
  focus: function(){}, setSelectionRange: function(a,b){ this.selectionStart = a; this.selectionEnd = b; },
  dispatchEvent: function(){} };
function sourceEl(){ return ta; }
"""
    body = r"""
const cases = [];
function push(name, ok, detail) { cases.push({name, ok: !!ok, detail: detail || ""}); }

ta.value = "line1\nline2\nline3"; ta.selectionStart = 0; ta.selectionEnd = 0;
__desknoteSourceCommand("prefixLine", {prefix: "- "});
push("prefix_line", ta.value === "- line1\nline2\nline3" && ta.selectionStart === 2, ta.value);

ta.value = "abc def abc"; ta.selectionStart = 0; ta.selectionEnd = 3;
__desknoteSourceCommand("wrap", {left: "**", right: "**"});
push("wrap_sel", ta.value === "**abc** def abc" && ta.selectionStart === 2 && ta.selectionEnd === 5, ta.value);

ta.value = "line1\nline2\nline3"; ta.selectionStart = 2; ta.selectionEnd = 2;
__desknoteSourceCommand("duplicateLine");
push("duplicate_line", ta.value === "line1\nline1\nline2\nline3", ta.value);

ta.value = "A\nB\nC"; ta.selectionStart = 2; ta.selectionEnd = 2;
__desknoteSourceCommand("moveLineUp");
push("move_up", ta.value === "B\nA\nC" && ta.selectionStart === 0, ta.value);
ta.value = "A\nB\nC"; ta.selectionStart = 0; ta.selectionEnd = 0;
__desknoteSourceCommand("moveLineDown");
push("move_down", ta.value === "B\nA\nC" && ta.selectionStart === 2, ta.value);

ta.value = "x abc y abc"; ta.selectionStart = 0; ta.selectionEnd = 0;
let r = __desknoteSourceFind({what: "abc", match_case: false, wrap: true, direction: "next"});
push("find_next", r.ok && ta.selectionStart === 2 && ta.selectionEnd === 5, JSON.stringify([r, ta.selectionStart]));
r = __desknoteSourceFind({what: "abc", match_case: false, wrap: true, direction: "next"});
push("find_next_2", r.ok && ta.selectionStart === 8, JSON.stringify([r, ta.selectionStart]));
r = __desknoteSourceFind({what: "abc", match_case: false, wrap: true, direction: "next"});
push("find_wrap", r.ok && ta.selectionStart === 2, JSON.stringify([r, ta.selectionStart]));
r = __desknoteSourceFind({what: "abc", replacement: "Z", replace_all: true});
push("replace_all", r.ok && r.count === 2 && ta.value === "x Z y Z", JSON.stringify([r, ta.value]));

ta.value = "x abc y abc"; ta.selectionStart = 2; ta.selectionEnd = 5;
r = __desknoteSourceFind({what: "abc", replacement: "ZZ", replace_current: true});
push("replace_current", r.ok && r.replaced === 1 && ta.value === "x ZZ y abc", JSON.stringify([r, ta.value]));

ta.value = "a\nb\nc"; ta.selectionStart = 0; ta.selectionEnd = 0;
__desknoteSourceCommand("setLine", {line: 2});
push("set_line", ta.selectionStart === 4 && ta.selectionEnd === 4, ta.selectionStart);
ta.value = "aaa\nbbb"; ta.selectionStart = 0; ta.selectionEnd = 0;
__desknoteSourceCommand("gotoLineSelect", {line: 1});
push("goto_line_select", ta.selectionStart === 4 && ta.selectionEnd === 7, JSON.stringify([ta.selectionStart, ta.selectionEnd]));
r = __desknoteSourceFind({what: "a.a", regex: true, match_case: false, wrap: true, direction: "next"});
push("find_regex", r.ok && ta.selectionStart === 0, JSON.stringify([r, ta.selectionStart]));

ta.value = "foo=1; foo=2"; ta.selectionStart = 0; ta.selectionEnd = 0;
r = __desknoteSourceFind({what: "foo=(\\d+)", regex: true, replacement: "bar:$1", replace_all: true});
push("regex_replace_all_backref", r.ok && r.count === 2 && ta.value === "bar:1; bar:2", JSON.stringify([r, ta.value]));

ta.value = "x\ny\nz"; ta.selectionStart = 4; ta.selectionEnd = 4;
r = __desknoteSourceFind({get_line: true});
push("get_line", r.ok && r.line === 2, JSON.stringify(r));
r = __desknoteSourceFind({get_sel: true});
push("get_sel_empty", r.ok && r.text === "", JSON.stringify(r));
ta.selectionStart = 2; ta.selectionEnd = 3;
r = __desknoteSourceFind({get_sel: true});
push("get_sel", r.ok && r.text === "y", JSON.stringify(r));

process.stdout.write(JSON.stringify(cases));
"""
    script = preamble + chunk + body
    proc = subprocess.run(
        ["node", "-e", script],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        cwd=str(ROOT),
        check=False,
    )
    assert proc.returncode == 0, proc.stderr or proc.stdout
    for row in json.loads(proc.stdout):
        assert row["ok"], row
