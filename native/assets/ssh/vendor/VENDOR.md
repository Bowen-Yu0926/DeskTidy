# xterm.js vendor 记录（SSH 终端）

官方 npm release 原样 vendored，未改动任何文件（JS 尾部 `sourceMappingURL`
指向未随包分发的 .map，仅影响 DevTools，不影响运行）。升级时整包替换并
更新本文件与 `THIRD_PARTY_NOTICES.md`。

获取日期：2026-12-21。来源：npm registry 官方包，下载后逐包校验
tarball 的 sha512 与 registry `dist.integrity` 一致（下表 integrity）。

| 包 | 版本 | tarball | integrity (sha512, base64) |
|---|---|---|---|
| @xterm/xterm | 6.0.0 | https://registry.npmjs.org/@xterm/xterm/-/xterm-6.0.0.tgz | TQwDdQGtwwDt+2cgKDLn0IRaSxYu1tSUjgKarSDkUM0ZNiSRXFpjxEsvc/Zgc5kq5omJ+V0a8/kIM2WD3sMOYg== |
| @xterm/addon-fit | 0.11.0 | https://registry.npmjs.org/@xterm/addon-fit/-/addon-fit-0.11.0.tgz | jYcgT6xtVYhnhgxh3QgYDnnNMYTcf8ElbxxFzX0IZo+vabQqSPAjC3c1wJrKB5E19VwQei89QCiZZP86DCPF7g== |
| @xterm/addon-search | 0.16.0 | https://registry.npmjs.org/@xterm/addon-search/-/addon-search-0.16.0.tgz | 9OeuBFu0/uZJPu+9AHKY6g/w0Czyb/Ut0A5t79I4ULoU4IfU5BEpPFVGQxP4zTTMdfZEYkVIRYbHBX1xWwjeSA== |
| @xterm/addon-web-links | 0.12.0 | https://registry.npmjs.org/@xterm/addon-web-links/-/addon-web-links-0.12.0.tgz | 4Smom3RPyVp7ZMYOYDoC/9eGJJJqYhnPLGGqJ6wOBfB8VxPViJNSKdgRYb8NpaM6YSelEKbA2SStD7lGyqaobw== |

tarball sha256：

- xterm-6.0.0.tgz `908e66e04af6c8dc6b00dd3b54de088e2e81e5ed866284fd6c2fb3c2d1c7a3f6`
- addon-fit-0.11.0.tgz `26003b4517a132b64e4ff228fd88a5fda3fff5e606c76093f6dcff772e9ecec0`
- addon-search-0.16.0.tgz `e9d0795c72f4de749ed996ad7868f0738b44f37cee1e483be81977cefd7f4f81`
- addon-web-links-0.12.0.tgz `bf463cfff1af4bb1903509830c62ed06bcd0589039f15ea5fba71d7bae5a86da`

随包文件（UMD 构建，浏览器全局 `Terminal` / `FitAddon` / `SearchAddon` /
`WebLinksAddon`）与 sha256：

- `xterm.js`（lib/xterm.js）`14903579ff54664cd72f8e8699e6961a6272c21863ec1c3b118cdc8af5d4a972`
- `xterm.css`（css/xterm.css）`854a7c0fb70e8b1a083c16797ab827299fb18744f5ad34f227b48337e33293c6`
- `addon-fit.js`（lib/addon-fit.js）`ba3ea256ce0620a0992a197d6c9baea64823fc93d8da07a9e366ca9943c18527`
- `addon-search.js`（lib/addon-search.js）`7bc1b8c7b3549411f6f6f779524c4ded6ca621fd80d64b40a70ae7c78aefbf55`
- `addon-web-links.js`（lib/addon-web-links.js）`b74864125ef3889753b94e61eb4dabb99b2a27f920f0c9a7bd53cbe6d10f032a`
- `LICENSE`（@xterm/xterm）`b569f629d00f2626a8100df2a1798210535621e42164dfd426a6fe5aac7b0ccd`
- `LICENSE.addon-fit` `e256f01188af527e4d06d21d06fbf785ae9c50d4b328bf03cbe0ba7f0aa4228f`
- `LICENSE.addon-search` / `LICENSE.addon-web-links` `689ceb10716bd7a87a804c14951d7c2b818cbd60aab83d540902470ce3b13444`

许可证：MIT（见各 LICENSE 文件）。上游：https://github.com/xtermjs/xterm.js
