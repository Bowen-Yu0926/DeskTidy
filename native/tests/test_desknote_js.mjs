// DeskNote page-logic tests: extract the [desknote-pure] sections from
// the asset pages and run them under node (no DOM). Covers the
// full-document source view (title/frontmatter round-trip), the
// visual-edit reserialization splice, change-post throttle tiers and
// the library incremental-render budget.
// Run: node native/tests/test_desknote_js.mjs
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const root = join(dirname(fileURLToPath(import.meta.url)), "..", "..");

function extractPure(rel) {
  const html = readFileSync(join(root, rel), "utf8");
  const start = html.indexOf("// [desknote-pure:start]");
  const end = html.indexOf("// [desknote-pure:end]");
  if (start < 0 || end < 0 || end <= start) {
    throw new Error(`pure section markers missing in ${rel}`);
  }
  return html.slice(start, end);
}

const ctx = vm.createContext({ console });
vm.runInContext(extractPure("native/assets/md_preview/wysiwyg_native.html"), ctx);
vm.runInContext(extractPure("native/assets/online_notes/notes_library.html"), ctx);

let failures = 0;
function eq(name, got, want) {
  if (got !== want) {
    failures++;
    console.log(`FAIL ${name}:\n  got  ${JSON.stringify(got)}\n  want ${JSON.stringify(want)}`);
  }
}
function ok(name, cond) {
  if (!cond) {
    failures++;
    console.log(`FAIL ${name}`);
  }
}

const {
  parseDocHead, splitTitleBody, replaceTitleInDoc,
  spliceReserializedBody, normalizeBlockKey, segmentBlocks,
  changePostTiming, computeRenderBudget,
} = ctx;

// --- Full-document source view: head parse + title replace -------------
const docs = [
  "# Title\n\nbody\n",
  "##  Title  ##\n\n\n\nbody\n",
  "---\ntitle: x\ntags:\n  - a\n---\n\n# Head\n\nbody\n",
  "---\ntitle: x\n---\n\nbody only\n",
  "body only\n\n- a\n* b\n",
  "\n\nleading blanks\n",
  "#\n\nseed\n",
  "## Title\r\n\r\nbody\r\n",
  "#tag not title\nbody\n",
  "---\n\nprose\n\n---\n\n# Not title\n",
];
for (const doc of docs) {
  const parts = splitTitleBody(doc);
  // Unedited round-trip: composing with the document's own title is
  // byte-identical (source view shows exactly this text).
  eq(`identity ${JSON.stringify(doc.slice(0, 24))}`,
     replaceTitleInDoc(doc, parts.title), doc);
}
{
  const head = parseDocHead("---\ntitle: x\n---\n\n# Head\n\nbody\n");
  ok("fm parsed", head.fm === "---\ntitle: x\n---\n" && head.hasTitle &&
     head.title === "Head");
  eq("fm body", splitTitleBody("---\ntitle: x\n---\n\n# Head\n\nbody\n").body,
     "body\n");
  eq("title change keeps fm+blanks",
     replaceTitleInDoc("---\ntitle: x\n---\n\n# Head\n\nbody\n", "New"),
     "---\ntitle: x\n---\n\n# New\n\nbody\n");
  eq("title clear keeps fm+body",
     replaceTitleInDoc("---\ntitle: x\n---\n\n# Head\n\nbody\n", ""),
     "---\ntitle: x\n---\n\nbody\n");
  eq("title insert after fm",
     replaceTitleInDoc("---\ntitle: x\n---\n\nbody\n", "New"),
     "---\ntitle: x\n---\n\n# New\n\nbody\n");
  eq("title insert body-only",
     replaceTitleInDoc("body\n", "New"), "# New\n\nbody\n");
  eq("level preserved on change",
     replaceTitleInDoc("### Old\n\nbody\n", "New"), "### New\n\nbody\n");
  eq("clear title body-only result",
     replaceTitleInDoc("# Old\n\nbody\n", ""), "body\n");
  ok("thematic break not fm",
     !parseDocHead("---\n\nprose\n\n---\n\n# Head\n").hasTitle);
  ok("fm list item yaml",
     parseDocHead("---\ntags:\n- a\n- b\n---\n# T\n\nx\n").hasTitle);
}

// --- Reserialization splice ---------------------------------------------
{
  // Unchanged blocks keep original formatting; edited block is new.
  const orig = "* a\n* b\n\npara _em_ text\n\n1) one\n2) two\n";
  const next = "- a\n- b\n\npara *em* edited\n\n1. one\n2. two\n";
  eq("splice markers+emphasis", spliceReserializedBody(orig, next),
     "* a\n* b\n\npara *em* edited\n\n1) one\n2) two\n");
}
{
  // Blank-line runs between unchanged blocks survive.
  const orig = "one\n\n\n\ntwo\n\nthree\n";
  const next = "one\n\ntwo edited\n\nthree\n";
  eq("splice blank lines", spliceReserializedBody(orig, next),
     "one\n\ntwo edited\n\nthree\n");
  const orig2 = "one\n\n\n\ntwo\n";
  const next2 = "one\n\ntwo\n\nadded\n";
  eq("splice keeps sep before unchanged",
     spliceReserializedBody(orig2, next2), "one\n\n\n\ntwo\n\nadded\n");
}
{
  // Semantic edits are never reverted by normalization.
  eq("bold added kept",
     spliceReserializedBody("plain text\n", "**plain** text\n"),
     "**plain** text\n");
  eq("heading level kept",
     spliceReserializedBody("## Head\n", "### Head\n"), "### Head\n");
  eq("task state kept",
     spliceReserializedBody("- [ ] todo\n", "- [x] todo\n"),
     "- [x] todo\n");
  eq("link target kept",
     spliceReserializedBody("[a](https://x.example)\n",
                            "[a](https://y.example)\n"),
     "[a](https://y.example)\n");
}
{
  // Table separator + alignment, setext, thematic break, quote spacing.
  const orig = "| a | b |\n|:-|-:|\n| 1 | 2 |\n\nTitle\n=====\n\n* * *\n\n>quoted\n";
  const next = "| a | b |\n| :--- | ---: |\n| 1 | 2 |\n\n# Title\n\n---\n\n> quoted\n\nnew para\n";
  eq("splice table/setext/hr/quote", spliceReserializedBody(orig, next),
     orig + "\nnew para\n");
}
{
  // Code fence spelling normalized, content exact; edited code is new.
  const orig = "~~~js\nconst  x = 1;\n~~~\n\ntail\n";
  const next = "```js\nconst  x = 1;\n```\n\ntail edited\n";
  eq("splice fence", spliceReserializedBody(orig, next),
     "~~~js\nconst  x = 1;\n~~~\n\ntail edited\n");
  const next2 = "```js\nconst x = 2;\n```\n\ntail\n";
  eq("code edit kept", spliceReserializedBody(orig, next2), next2);
}
{
  // Deletion, insertion, duplication, reorder: result must segment to
  // exactly the reserialized block sequence.
  const orig = "a\n\nb\n\nc\n\nd\n";
  for (const next of ["a\n\nc\n\nd\n", "a\n\nx\n\nb\n\nc\n\nd\n",
                      "a\n\nb\n\nb\n\nc\n\nd\n", "d\n\nc\n\nb\n\na\n",
                      "completely\n\nnew\n"]) {
    const out = spliceReserializedBody(orig, next);
    const keys = segmentBlocks(out).blocks.map((b) => normalizeBlockKey(b.text));
    const want = segmentBlocks(next).blocks.map((b) => normalizeBlockKey(b.text));
    eq(`splice sequence ${JSON.stringify(next.slice(0, 12))}`,
       keys.join("|"), want.join("|"));
  }
  eq("splice empty next", spliceReserializedBody(orig, ""), "");
  eq("splice empty orig", spliceReserializedBody("", "x\n"), "x\n");
}
{
  // Large document: localized edit splices fast and preserves the rest.
  const blocks = [];
  for (let i = 0; i < 5000; i++) blocks.push(`* item ${i} with some text`);
  const orig = blocks.join("\n\n") + "\n";
  const nextBlocks = blocks.map((b) => b.replace("* ", "- "));
  nextBlocks[2500] = "- item 2500 edited";
  const next = nextBlocks.join("\n\n") + "\n";
  const t0 = Date.now();
  const out = spliceReserializedBody(orig, next);
  const ms = Date.now() - t0;
  ok("large splice preserves markers",
     out.startsWith("* item 0") && out.includes("- item 2500 edited") &&
     out.includes("* item 4999"));
  console.log(`large splice (5000 blocks, ${orig.length} chars): ${ms}ms`);
  ok("large splice under 2s", ms < 2000);
}

// --- Throttle tiers + render budget --------------------------------------
eq("timing small", changePostTiming(1000).debounce, 150);
eq("timing medium", changePostTiming(100000).debounce, 300);
eq("timing large", changePostTiming(500000).debounce, 600);
eq("timing huge", changePostTiming(2000000).maxWait, 5000);
eq("budget small library", computeRenderBudget(500, 400, -1, 0), 500);
eq("budget capped", computeRenderBudget(5000, 400, -1, 0), 400);
eq("budget grows", computeRenderBudget(5000, 1200, -1, 0), 1200);
eq("budget covers active", computeRenderBudget(5000, 400, 900, 0), 950);
eq("budget multi renders all", computeRenderBudget(5000, 400, -1, 3), 5000);
eq("budget clamps to total", computeRenderBudget(700, 4000, -1, 0), 700);

if (failures) {
  console.log(`test_desknote_js: ${failures} failure(s)`);
  process.exit(1);
}
console.log("test_desknote_js: all passed");
