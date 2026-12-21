# Native third-party

## WebView2 (DeskNote WYSIWYG)

Slim extract used by the build:

- `webview2-include/` — `WebView2.h`, `WebView2EnvironmentOptions.h`
- `webview2-x64/` — `WebView2LoaderStatic.lib` (+ optional DLL)

Full NuGet package (optional cache) may live under `Microsoft.Web.WebView2/`.
Refresh from: https://www.nuget.org/packages/Microsoft.Web.WebView2

## QR Code generator (身份验证器二维码导出)

- `qrcodegen/` — Nayuki QR Code generator library (C++), MIT License.
  Copyright (c) Project Nayuki. Source:
  https://github.com/nayuki/QR-Code-generator (`cpp/qrcodegen.hpp` +
  `cpp/qrcodegen.cpp`, vendored unmodified; license header retained
  in both files).

## xterm.js (SSH 终端 DeskTerm)

官方 npm release 原样 vendored 在 `native/assets/ssh/vendor/`
（运行时资产，随安装包分发），版本/哈希/许可证见该目录
`VENDOR.md` 与各 `LICENSE*` 文件，登记于根目录
`THIRD_PARTY_NOTICES.md`。升级整包替换并同步两处记录。
