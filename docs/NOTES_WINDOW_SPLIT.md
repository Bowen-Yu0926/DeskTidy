# notes_window.cpp 拆分方案（先行步已落地，后续按序推进）

状态：2026-12-21 先行步完成。`native/src/notes_window.cpp` 拆分前 19,949 行 /
`notes_window.h` 725 行，`NotesWindow` 方法约 259 个，匿名命名空间 13 处。
目标不是一次性大重构，而是每步「抽纯逻辑 → header-only model → 无头测试 →
CMake/CI 注册」，行为不变、单步可回滚。已用此模式落地的先例：
`notes_title_model.h`、`notes_find_guard.h`、`security_guards.h` 等。

## 已完成（先行步）

`notes_text_model.h`（208 行，`notestext::`）：从文件顶部匿名命名空间原样抽出
文本/路径分类纯逻辑——`PathLooksCloudNotes`、`IsOnlineNotePath`、
`LooksLikeEmptyMarkdownSeed`、`CountTextStats`、`IsImageDropSuffix`、
`IsOpenableSuffix`、`LowerSuffix`、`FileBaseName`、`IsHostsPath`、
`NormalizeNewlinesForCompare`、`HostsTextForWrite`、`PathIsMarkdownFile`、
`IsOpenablePath`。`notes_window.cpp` 以 `using notestext::…` 接线，调用点零改动，
净减约 152 行。唯一改写：两处 `_wcsicmp`（目标串纯 ASCII）换成 ASCII 折叠比较，
对所有输入结果一致。测试：`test_notes_text_model`（CMake + CI + Linux 集）。

同批按同一模式给三个零测试高风险模块抽了纯核（见下「模式」）：
`pin_store_model.h`、`app_prefs_parse.h`、`notes_cloud_model.h`，各带测试。

## 模式（每步照此做）

1. 只抽与 Win32/窗口状态无关的纯函数；依赖平台 codec 的用模板注入
   （如 `pinmodel::ParsePinsJson(json, widen)`，生产传 `WidenUtf8`）。
2. 函数体原样搬运，只加 `inline` + 命名空间；必须改写的点在头文件注释里
   写明等价性理由。
3. 原 `.cpp` 留 `using` 声明或同名转发函数，调用点不改。
4. 同步加 `native/tests/test_<module>.cpp`（Linux 可跑、`-Wall -Wextra
   -Werror` 干净）、CMake target、CI 名单、Linux 纯逻辑集名单。
5. 一步一个提交面：不同时改行为。发现疑似 bug（如指纹 FNV 常量）只记录不顺手改。

## 后续候选（按风险/收益排序，行数为 2026-12-21 测量近似）

| 序 | 候选模块 | 内容 | 约行数 | 前置 |
|----|----------|------|--------|------|
| 2 | `notes_lib_json_model.h` | 顶部 `JsonEscLib`/`LibJson*` 在线库 JSON 扫描 | ~300 | 无；注意与 `paths_util` JSON 工具去重评估 |
| 3 | `notes_file_identity_model.h` | `HashFileBytes`/`CanonicalPathForCompare`/`SameFileOnDisk` 的纯比较部分 | ~150 | 文件系统调用留在 cpp，注入存在性/身份查询 |
| 4 | `notes_tab_model.h` | 标签/会话状态的纯变换（标题回退、未命名判定、在线标题调和，现匿名命名空间 ~3.5k 行区） | ~400 | 先给标题模型补齐用例 |
| 5 | `notes_export_model.h` | 导出文件名/格式判定纯逻辑（export/print 方法群约 1.1k 行） | ~200 | 与 `docx_export` 边界先划清 |
| 6 | 方法群分文件 | 按域把 `NotesWindow` 方法移入 `notes_window_tabs.cpp` / `_sidebar.cpp` / `_cloud.cpp` / `_editor.cpp`（同类多文件，不改类接口） | 每文件 2–3k | 1–5 完成、且无并行改动同一文件时 |

方法群规模参考（按方法名归类近似）：open/save/io 57 方法 ~3.2k 行；
editor/format/source 59 ~2.4k；tabs/session 42 ~2.8k；sidebar/tree 29 ~2.3k；
window/chrome/menu 27 ~2.4k；export/print 7 ~1.1k；cloud/online 6 ~0.65k；
other 32 ~3.5k。归类只用于排期，不作为拆分边界依据——边界以依赖方向为准：
纯逻辑先出，窗口状态最后动。

## 已知重复（拆分时顺手收敛，勿单独大改）

- `LowerSuffix`/`FileBaseName`/`IsOpenableSuffix` 在 `notes_library.cpp`
  有另一份实现；第 2 步后可让其改用 `notestext::`。
- 多个 store 各自手写 JSON 字符串扫描（pin/prefs/cloud/library）；
  收敛方向是共用 `paths_util.h` 的完整性守卫 + 各模块 model，不强行统一解析器。

## 红线

- 源码面（source view）相关代码在并行改动期间不抽、不移位。
- 不改 `notes_window.h` 的类接口来「配合」拆分；多文件拆分靠同类多 `.cpp`。
- 每步后跑 Linux 纯逻辑集 + `git diff --check`；Windows 全量构建由 CI 验证，
  本地 Linux 无法验证 Win32 接线时在交付说明中明示。
