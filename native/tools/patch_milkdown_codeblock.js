// Patch @milkdown/components' code-block NodeView for DeskNote.
//
// Root cause of caret jumping to line 1 when pressing Enter on a code line with
// leading whitespace (e.g. " " on the last line):
// 1. forwardUpdate() called this.view.dispatch(tr) without setting
//    this.updating = true, so ProseMirror's selectionToDOM() synchronously
//    re-entered setSelection() -> this.cm.dispatch() while CodeMirror 6 was
//    still inside EditorView.update, throwing a re-entrancy error and aborting
//    caret placement.
// 2. CodeMirrorBlock lacked ignoreMutation() { return true; }, so ProseMirror's
//    DOMObserver observed CodeMirror's line-split DOM mutations and reset the
//    selection to the start of the code block (line 1).
//
// Usage: node patch_milkdown_codeblock.js <path-to-node_modules>
const fs = require("fs");
const path = require("path");

const root = process.argv[2];
if (!root) {
  console.error("usage: node patch_milkdown_codeblock.js <node_modules>");
  process.exit(2);
}
const target = path.join(
  root,
  "@milkdown",
  "components",
  "lib",
  "code-block",
  "index.js",
);
if (!fs.existsSync(target)) {
  console.error("not found: " + target);
  process.exit(2);
}

let s = fs.readFileSync(target, "utf8");
if (s.includes("DeskNote: guard re-entrant forwardUpdate")) {
  console.log("already patched: " + target);
  process.exit(0);
}

function replaceOnce(needle, replacement, label) {
  const at = s.indexOf(needle);
  if (at < 0) throw new Error("patch anchor not found: " + label);
  if (s.indexOf(needle, at + 1) >= 0) {
    throw new Error("patch anchor is ambiguous: " + label);
  }
  s = s.slice(0, at) + replacement + s.slice(at + needle.length);
}

replaceOnce(
  `        tr.setSelection(TextSelection.create(tr.doc, selFrom, selTo));
        this.view.dispatch(tr);`,
  `        tr.setSelection(TextSelection.create(tr.doc, selFrom, selTo));
        // DeskNote: guard re-entrant forwardUpdate -> ProseMirror -> setSelection -> cm.dispatch
        this.updating = true;
        try {
          this.view.dispatch(tr);
        } finally {
          this.updating = false;
        }`,
  "forwardUpdate",
);

replaceOnce(
  `  setSelection(anchor, head) {
    if (!this.initialized) {
      this.initializeCodeMirror();
    }
    if (!this.cm.dom.isConnected) return;
    this.cm.focus();
    this.updating = true;
    try {
      this.cm.dispatch({ selection: { anchor, head } });
    } finally {
      this.updating = false;
    }
  }`,
  `  setSelection(anchor, head) {
    if (!this.initialized) {
      this.initializeCodeMirror();
    }
    if (!this.cm.dom.isConnected || this.updating) return;
    const len = this.cm.state.doc.length;
    const a = Math.max(0, Math.min(len, anchor));
    const h = Math.max(0, Math.min(len, head));
    const cur = this.cm.state.selection.main;
    if (this.cm.hasFocus && cur.anchor === a && cur.head === h) return;
    this.cm.focus();
    this.updating = true;
    try {
      this.cm.dispatch({ selection: { anchor: a, head: h } });
    } finally {
      this.updating = false;
    }
  }`,
  "setSelection",
);

replaceOnce(
  `  stopEvent() {
    return true;
  }`,
  `  stopEvent() {
    return true;
  }
  ignoreMutation() {
    return true;
  }`,
  "ignoreMutation",
);

fs.writeFileSync(target, s);
console.log("patched " + target);
