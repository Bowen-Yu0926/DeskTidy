# Third-Party Notices / 第三方声明

DeskTidy bundles third-party open-source components. Their licenses and copyright notices are listed below. The full license texts are available at the upstream URLs.

本产品包含以下第三方开源组件。各组件的许可证与版权信息列于下方，完整许可证文本请参见对应上游地址。

## Bundled runtime components / 随产品分发的组件

### Milkdown Crepe (DeskNote WYSIWYG editor)
- Version / 版本: 7.23.0 (and transitive Milkdown/ProseMirror packages)
- License: MIT
- Upstream: https://github.com/Milkdown/milkdown
- Files: `native/assets/md_preview/vendor/desknote-editor.js`, `desknote-editor.css`
- Copyright: Milkdown contributors, ProseMirror contributors and related package authors.
- Note: rebuilt from `native/tools/crepe_entry.js` with local customizations; see that source for the exact package graph (`native/tools/package-lock.json`).

### marked
- Version / 版本: 12.0.2 (per the banner in the bundled file)
- License: MIT (per the banner in the bundled file)
- Upstream: https://github.com/markedjs/marked
- Files: `assets/md_preview/vendor/marked.min.js` (copied into the installed `assets/md_preview/vendor/` at build time)
- Copyright: Copyright (c) 2011-2024, Christopher Jeffrey.

### Highlight.js
- Version / 版本: 11.9.0 (git: f47103d4f1, per the banner in the bundled file)
- License: BSD-3-Clause (per the banner in the bundled file)
- Upstream: https://github.com/highlightjs/highlight.js
- Files: `assets/md_preview/vendor/highlight.min.js`, `highlight-github.min.css` (GitHub theme)
- Copyright: (c) 2006-2023 Highlight.js contributors (the bundled banner's copyright line reads "undefined and other contributors").

### KaTeX
- Version / 版本: 0.16.11 (version string embedded in the bundled file; the bundle carries no license banner)
- License: MIT (upstream license; no license header in the bundled files)
- Upstream: https://github.com/KaTeX/KaTeX
- Files: `assets/md_preview/vendor/katex.min.js`, `katex-auto-render.min.js`, `katex.min.css`, `fonts/KaTeX_*`
- Copyright: KaTeX contributors.

### Mermaid
- Version / 版本: not stated in the bundled file (no license banner; the bundle embeds DOMPurify 3.0.9 and KaTeX 0.16.9, per their embedded notices)
- License: MIT (upstream license; no license header for Mermaid itself in the bundled file). Embedded DOMPurify is Apache-2.0 OR MPL-2.0, (c) Cure53 and other contributors, per its embedded `@license` notice.
- Upstream: https://github.com/mermaid-js/mermaid
- Files: `assets/md_preview/vendor/mermaid.min.js`
- Copyright: Mermaid contributors.

### xterm.js (SSH terminal)
- Version / 版本: @xterm/xterm 6.0.0, @xterm/addon-fit 0.11.0, @xterm/addon-search 0.16.0, @xterm/addon-web-links 0.12.0
- License: MIT
- Upstream: https://github.com/xtermjs/xterm.js
- Files: `native/assets/ssh/vendor/xterm.js`, `xterm.css`, `addon-fit.js`, `addon-search.js`, `addon-web-links.js` (official npm release builds, vendored unmodified; per-package `LICENSE*` files alongside, provenance and hashes in `native/assets/ssh/vendor/VENDOR.md`)
- Copyright: Copyright (c) 2017-2019, The xterm.js authors; Copyright (c) 2014-2016, SourceLair Private Company; Copyright (c) 2012-2013, Christopher Jeffrey.

### jsQR
- Version / 版本: not stated in the bundled file (no license banner)
- License: Apache-2.0 (upstream license; no license header in the bundled file)
- Upstream: https://github.com/cozmo/jsQR
- Files: `native/assets/dialogs/jsQR.js`
- Copyright: Cosmo Wolfe and jsQR contributors.

### QR Code generator (qrcodegen, C++)
- License: MIT (per the header in the bundled source)
- Upstream: https://www.nayuki.io/page/qr-code-generator-library
- Files: `native/third_party/qrcodegen/qrcodegen.hpp`, `qrcodegen.cpp`
- Copyright: Copyright (c) Project Nayuki.

### Microsoft Edge WebView2
- Components: WebView2 SDK headers and loader binaries
- License: MIT
- Upstream: https://learn.microsoft.com/microsoft-edge/webview2/
- Files: `native/third_party/webview2-include/`, `native/third_party/webview2-x64/`
- Copyright: Microsoft Corporation.

### Argon2 (phc-winner-argon2)
- License: CC0-1.0 OR Apache-2.0
- Upstream: https://github.com/P-H-C/phc-winner-argon2
- Files: `native/third_party/argon2/`, `native/third_party/argon2/NOTICE.txt`
- Copyright: Argon2 reference implementation authors.

### TweetNaCl
- License: Public domain
- Upstream: https://tweetnacl.cr.yp.to/
- Files: `native/third_party/tweetnacl/`
- Copyright: Daniel J. Bernstein, Bernard van Gastel, Wesley Janssen, Tanja Lange, Peter Schwabe, Sjaak Smetsers.
- Note: uses only the Ed25519 verify path (`crypto_sign_open`); `randombytes` is replaced with an aborting shim so the client cannot sign.

### fd (file search utility)
- License: MIT OR Apache-2.0
- Upstream: https://github.com/sharkdp/fd
- Files: `assets/fd/fd.exe`, `assets/fd/NOTICE.txt`
- Copyright: David Peter and fd contributors.

## Build-time tools / 仅构建期使用（不随产品分发）

### esbuild
- Version / 版本: 0.25.0
- License: MIT
- Upstream: https://github.com/evanw/esbuild
- Used by `native/tools/build_crepe.js` to produce the editor bundle.

## Notes / 说明

- Most of the above licenses require that the copyright notice and permission notice be included with distributed copies. This file is installed alongside the application (`THIRD_PARTY_NOTICES.md` in the install directory, see `installer/DeskTidy.iss` / `installer/DeskTidyNative.iss`) and, together with the per-directory NOTICE files and upstream license texts, satisfies that requirement.
- Where a bundled minified file carries no license banner, the entry above says so explicitly and gives the upstream license instead of inventing a header.
- If you redistribute modified bundles, regenerate `desknote-editor.{js,css}` from `native/tools/` and keep this notice in sync with `native/tools/package-lock.json`.
