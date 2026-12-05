/* bridge_native.js — deskNote offline Markdown viewer (WebView2, marked v12) */
(function () {
  "use strict";

  var suppressScrollEmit = false;
  var mermaidId = 0;
  var lastHeadings = [];

  function post(msg) {
    try {
      if (window.chrome && chrome.webview && chrome.webview.postMessage) {
        chrome.webview.postMessage(typeof msg === "string" ? msg : JSON.stringify(msg));
      }
    } catch (e) {}
  }

  function stripFrontMatter(md) {
    if (!md || md.indexOf("---") !== 0) return md;
    var end = md.indexOf("\n---", 3);
    if (end < 0) return md;
    var after = md.slice(end + 4);
    if (after.charAt(0) === "\n") after = after.slice(1);
    return after;
  }

  function slugify(text) {
    return String(text || "")
      .trim()
      .toLowerCase()
      .replace(/[^\w\u4e00-\u9fff\- ]+/g, "")
      .replace(/\s+/g, "-")
      .replace(/-+/g, "-")
      .replace(/^-|-$/g, "") || "section";
  }

  function escapeHtml(s) {
    return String(s)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;")
      .replace(/'/g, "&#39;");
  }

  function preprocessFootnotes(md) {
    var defs = {};
    var lines = md.split("\n");
    var body = [];
    var defRe = /^\[\^([^\]]+)\]:\s*(.*)$/;
    for (var i = 0; i < lines.length; i++) {
      var m = lines[i].match(defRe);
      if (m) defs[m[1]] = m[2];
      else body.push(lines[i]);
    }
    var text = body.join("\n");
    text = text.replace(/\[\^([^\]]+)\]/g, function (_, key) {
      var safeKey = escapeHtml(key);
      return (
        '<sup class="fn-ref"><a href="#fn-' + safeKey + '" id="fnref-' + safeKey +
        '">[' + safeKey + "]</a></sup>"
      );
    });
    var keys = Object.keys(defs);
    if (keys.length) {
      text += '\n\n<div class="footnote"><ol>';
      for (var k = 0; k < keys.length; k++) {
        var key = keys[k];
        var safeKey = escapeHtml(key);
        text +=
          '<li id="fn-' + safeKey + '">' + escapeHtml(defs[key]) +
          ' <a href="#fnref-' + safeKey + '">↩</a></li>';
      }
      text += "</ol></div>";
    }
    return text;
  }

  function buildTocHtml(headings) {
    if (!headings.length) return "";
    var html = '<div class="toc"><div class="toc-title">目录</div><ul>';
    for (var i = 0; i < headings.length; i++) {
      var h = headings[i];
      html +=
        "<li style=\"margin-left:" + (h.level - 1) * 12 + 'px"><a href="#' +
        h.id + '">' + escapeHtml(h.text) + "</a></li>";
    }
    html += "</ul></div>";
    return html;
  }

  // marked v12 Renderer overrides still use classic signatures
  // (heading(text, level, raw) / code(code, infostring, escaped)), not tokens.
  // Calling this.parser.parseInline here throws: parser is undefined on Renderer.
  var markedConfigured = false;
  function ensureMarked() {
    if (markedConfigured || !window.marked) return;
    markedConfigured = true;
    marked.use({
      gfm: true,
      breaks: false,
      renderer: {
        heading: function (text, level, raw) {
          var plain = String(raw != null ? raw : text || "").replace(/<[^>]+>/g, "");
          var id = slugify(plain);
          lastHeadings.push({ level: level, text: plain, id: id });
          return (
            "<h" + level + ' id="' + id + '">' + text + "</h" + level + ">\n"
          );
        },
        code: function (code, infostring) {
          var src = code || "";
          var lang = String(infostring || "")
            .trim()
            .split(/\s+/)[0] || "";
          if (lang === "mermaid") {
            mermaidId += 1;
            return (
              '<div class="mermaid" id="mermaid-' +
              mermaidId +
              '">' +
              escapeHtml(src) +
              "</div>\n"
            );
          }
          var highlighted;
          try {
            if (lang && window.hljs && hljs.getLanguage(lang)) {
              highlighted = hljs.highlight(src, { language: lang }).value;
            } else if (window.hljs) {
              highlighted = hljs.highlightAuto(src).value;
            } else {
              highlighted = escapeHtml(src);
            }
          } catch (e) {
            highlighted = escapeHtml(src);
          }
          var cls = lang
            ? ' class="hljs language-' + escapeHtml(lang) + '"'
            : ' class="hljs"';
          return "<pre><code" + cls + ">" + highlighted + "</code></pre>\n";
        },
      },
    });
  }

  function sanitizeHtmlToRoot(root, html) {
    var tpl = document.createElement("template");
    tpl.innerHTML = html;
    var doc = tpl.content;
    var blocked = doc.querySelectorAll(
      "script, iframe, object, embed, applet, meta, base, link, form, style, svg, math, template, animate, set, use"
    );
    for (var i = 0; i < blocked.length; i++) {
      if (blocked[i].parentNode) {
        blocked[i].parentNode.removeChild(blocked[i]);
      }
    }
    var all = doc.querySelectorAll("*");
    for (var j = 0; j < all.length; j++) {
      var el = all[j];
      var attrs = el.attributes;
      for (var k = attrs.length - 1; k >= 0; k--) {
        var name = String(attrs[k].name || "").toLowerCase();
        var val = String(attrs[k].value || "").trim();
        if (name.indexOf("on") === 0 || name === "srcdoc") {
          el.removeAttribute(attrs[k].name);
          continue;
        }
        if (
          name === "href" ||
          name === "src" ||
          name === "xlink:href" ||
          name === "action" ||
          name === "formaction"
        ) {
          var cleanVal = val.replace(/[\u0000- ]+/g, "").toLowerCase();
          var badData = cleanVal.indexOf("data:") === 0 &&
            !/^data:image\/(png|jpe?g|gif|webp);base64,/i.test(cleanVal);
          if (
            cleanVal.indexOf("javascript:") === 0 ||
            cleanVal.indexOf("vbscript:") === 0 ||
            badData
          ) {
            el.removeAttribute(attrs[k].name);
          }
        }
      }
    }
    root.textContent = "";
    root.appendChild(doc);
  }

  function parseMarkdown(md) {
    lastHeadings = [];
    ensureMarked();
    return marked.parse(md);
  }

  function rewriteRelativeImages(root, baseUrl) {
    var imgs = root.querySelectorAll("img[src]");
    for (var i = 0; i < imgs.length; i++) {
      // DeskNote encodes a drag-resized width in the alt slot as "name|NN"
      // (see wysiwyg_native.html) so the plain markdown keeps it; strip it
      // here and render it as a width attribute.
      var alt = imgs[i].getAttribute("alt") || "";
      var bar = alt.lastIndexOf("|");
      if (bar >= 0) {
        var rawSpec = alt.slice(bar + 1).trim();
        var num = parseFloat(rawSpec);
        if (!isNaN(num) && num > 0) {
          imgs[i].setAttribute("alt", alt.slice(0, bar));
          if (num >= 16 && rawSpec.indexOf(".") < 0) {
            imgs[i].setAttribute("width", Math.round(num));
          } else if (num <= 4) {
            imgs[i].style.width = Math.round(num * 100) + "%";
            imgs[i].style.height = "auto";
          }
        }
      }
      if (!baseUrl) continue;
      var src = imgs[i].getAttribute("src") || "";
      if (
        !src ||
        /^(https?:|data:|file:|#)/i.test(src) ||
        src.indexOf("://") >= 0
      ) {
        continue;
      }
      var joined = String(baseUrl).replace(/\\/g, "/");
      if (joined.slice(-1) !== "/") joined += "/";
      imgs[i].setAttribute("src", joined + src.replace(/^\.\//, ""));
    }
  }

  function setTheme(theme) {
    var dark = String(theme || "").toLowerCase().indexOf("dark") >= 0;
    document.body.classList.toggle("theme-dark", dark);
  }

  function emitScroll() {
    if (suppressScrollEmit) return;
    var el = document.documentElement;
    var max = Math.max(1, el.scrollHeight - el.clientHeight);
    post({ type: "scroll", ratio: el.scrollTop / max });
  }

  // 图片是异步加载的：PrintToPdf 若在 load 之前触发，导出的 PDF 会缺图。
  // 等所有图片 settle（加载完成或报错），最多等 3s。
  function waitForImages(root) {
    var imgs = root.querySelectorAll("img");
    if (!imgs.length) return Promise.resolve();
    var pending = [];
    for (var i = 0; i < imgs.length; i++) {
      var im = imgs[i];
      if (im.complete) continue;
      pending.push(
        new Promise(function (res) {
          im.addEventListener("load", res, { once: true });
          im.addEventListener("error", res, { once: true });
        })
      );
    }
    if (!pending.length) return Promise.resolve();
    return Promise.race([
      Promise.all(pending),
      new Promise(function (res) { setTimeout(res, 3000); }),
    ]);
  }

  window.__desknoteSetMarkdown = function (md, opts) {
    opts = opts || {};
    setTheme(opts.theme);
    mermaidId = 0;
    var token = opts.token || 0;
    var raw = String(md || "");
    var text = stripFrontMatter(raw);
    text = preprocessFootnotes(text);
    var html = parseMarkdown(text);
    var toc = buildTocHtml(lastHeadings);
    if (toc && /\[TOC\]/i.test(raw)) {
      html = html.replace(/<p>\s*\[TOC\]\s*<\/p>/i, toc);
      html = html.replace(/\[TOC\]/i, toc);
    }
    var root = document.getElementById("content");
    sanitizeHtmlToRoot(root, html);
    rewriteRelativeImages(root, opts.baseUrl || "");
    try {
      if (window.renderMathInElement) {
        renderMathInElement(root, {
          delimiters: [
            { left: "$$", right: "$$", display: true },
            { left: "$", right: "$", display: false },
            { left: "\\(", right: "\\)", display: false },
            { left: "\\[", right: "\\]", display: true },
          ],
          throwOnError: false,
        });
      }
    } catch (e) {}
    // mermaid.run() 是 async：必须 await，否则图表还没画出来就 report，
    // 宿主侧随即 PrintToPdf 会导出空白/缺图的 PDF。
    var mermaidDone = Promise.resolve();
    try {
      if (window.mermaid) {
        mermaid.initialize({
          startOnLoad: false,
          securityLevel: "strict",
          theme: document.body.classList.contains("theme-dark") ? "dark" : "default",
        });
        var nodes = root.querySelectorAll(".mermaid");
        if (nodes.length) {
          mermaidDone = mermaid
            .run({ nodes: Array.prototype.slice.call(nodes) })
            .catch(function () {});
        }
      }
    } catch (e2) {}
    Promise.resolve(mermaidDone)
      .then(function () { return waitForImages(root); })
      .then(function () {
        // 再等一帧让 SVG / 图片的最终布局生效。不能只用 requestAnimationFrame：
        // WebView 被隐藏（后台页签、预览面板不可见）时 rAF 永远不触发，会导致
        // 导出卡到超时。这里 race 一个 rAF 与短延时，任一先到即继续。
        var rafDone = false;
        return new Promise(function (res) {
          try {
            requestAnimationFrame(function () {
              rafDone = true;
              setTimeout(res, 0);
            });
          } catch (e3) {}
          setTimeout(function () {
            if (!rafDone) res();
          }, 120);
        });
      })
      .then(function () {
        post({ type: "rendered", token: token });
      });
  };

  window.__desknoteSetScrollRatio = function (ratio) {
    suppressScrollEmit = true;
    var el = document.documentElement;
    var max = Math.max(0, el.scrollHeight - el.clientHeight);
    el.scrollTop = Math.max(0, Math.min(1, Number(ratio) || 0)) * max;
    setTimeout(function () { suppressScrollEmit = false; }, 80);
  };

  window.__desknoteGetScrollRatio = function () {
    var el = document.documentElement;
    var max = Math.max(1, el.scrollHeight - el.clientHeight);
    return el.scrollTop / max;
  };

  document.addEventListener("scroll", emitScroll);

  document.addEventListener("click", function (ev) {
    var a = ev.target.closest ? ev.target.closest("a") : null;
    if (!a) return;
    var href = a.getAttribute("href") || "";
    if (href.indexOf("#") === 0) return;
    if (href.indexOf("desknote-vault://") === 0) {
      ev.preventDefault();
      var q = {};
      href.replace(/[?&]([^=]+)=([^&]*)/g, function (_, k, v) {
        try { q[k] = decodeURIComponent(v || ""); } catch (e) { q[k] = v || ""; }
      });
      post({
        type: "vaultCopy",
        i: q.i || "",
        field: q.f || q.field || "pass",
        title: "",
        user: ""
      });
      return;
    }
    if (/^(https?:|mailto:)/i.test(href)) {
      ev.preventDefault();
      post({ type: "openExternal", href: href });
    }
  });

  try {
    if (window.chrome && chrome.webview) {
      chrome.webview.addEventListener("message", function (e) {
        var msg = e.data || {};
        if (msg.type === "set") {
          try {
            window.__desknoteSetMarkdown(msg.md || "", {
              theme: msg.theme || "",
              baseUrl: msg.baseUrl || "",
              token: msg.token || 0,
            });
          } catch (err) {
            var root = document.getElementById("content");
            if (root) {
              root.textContent =
                "预览渲染失败：" + (err && err.message ? err.message : String(err));
            }
            // 渲染失败也要回报，否则宿主侧会一直等到超时。
            post({ type: "rendered", token: msg.token || 0 });
          }
        } else if (msg.type === "scrollTo") {
          window.__desknoteSetScrollRatio(msg.ratio);
        } else if (msg.type === "getScroll") {
          post({ type: "scroll", ratio: window.__desknoteGetScrollRatio() });
        }
      });
    }
  } catch (e) {}

  function ready() {
    post({ type: "previewReady" });
  }
  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", ready);
  } else {
    ready();
  }
})();
