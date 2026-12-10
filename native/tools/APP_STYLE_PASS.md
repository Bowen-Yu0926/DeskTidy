# 全软件样式统一（APP_STYLE_PASS）

日期：2026-12-10。范围：**只改样式值，不改行为、文案、布局结构、控件增删**。
基准语言 = 分区预设改版（FENCE_STYLE_REDESIGN.md）确立的家族语言：低饱和中性底、
颜色只出现在强调色一个点；描边用发丝线；圆角主流 12–20、小控件 6–8；柔和多层投影；
字体 Microsoft YaHei UI / Segoe UI。

## 设计 token（中心定义）

HTML/WebView 侧的中心 token 就是 `src/ui_theme.cpp` 的 `Palette`（经
`UiThemeCssVars()` 注入 settings.html、todo、DeskNote 的 WebView）。本轮 7 套
调色板全部按家族骨架重调（id、名称、深/浅性质不变，只换色值）：

| token | 雾白（浅，mica） | 曜石（深，obsidian） | 说明 |
|---|---|---|---|
| window | #EDF1F4 | #111419 | 窗口底 |
| content | #F3F6F8 | #161A20 | 内容区底 |
| card | #FFFFFF | #1A1F26 | 卡片/抬升面 |
| card-sub | #EDF1F4 | #141920 | 次级面 |
| border | #D9E1E8 | #262D37 | 发丝描边 |
| text | #22303E | #EEF2F7 | 一级文字 |
| muted | #5C7185 | #9AA7B5 | 二级文字 |
| accent | #4F7EC4 | #7AA2F7 | 唯一的颜色点 |
| accent-soft | rgba(79,126,196,.12) | rgba(122,162,247,.16) | 选中/悬停底 |
| accent-hover / primary-hover | #3D68AC | #93B4F9 | |
| primary | #4F7EC4 | #7AA2F7 | 主按钮 |
| danger | #D83931 | #E5484D | 功能色，不动语义 |
| sidebar | #F8FAFB | #0C0F12 | 侧栏底（比 window 深/浅一档） |
| sidebar-muted | #71808F | #8593A3 | |
| nav-active | #4F7EC4 | #7AA2F7 | |

其余主题保留各自色相身份、套同一中性骨架，强调色与分区预设一一对应：
深海 accent #38BDF8（底 #0A1A28 家族）、青瓷（aurora，深底版）accent #3EC6AE /
primary #14A085→hover #0E7C6B、暮金（sunset）accent #E8A33D（底 #1D1510 家族）、
幻夜紫（midnight）大幅去饱和 accent #A79BDB、琉璃（liquid_glass，深底版）
accent #6FA8C9（家族 #3D7EA6 的提亮版）。

对话框（固定浅色）token：底 #F3F6F8 / 卡片 #FFFFFF / 描边 #DCE3E9（hover #C3CFDA）/
文字 #22303E / 次级 #5C7185 / 弱 #8494A3 / 强调 #4F7EC4（hover #3D68AC）/
强调软底 #E7EEF7 / 悬停面 #EDF1F4 / 圆角 12 / 阴影
`0 8px 24px rgba(31,46,61,.12), 0 0 0 1px rgba(31,46,61,.04)`。

圆角阶梯：卡片/对话框 12、面板 12–16、玻璃小部件 16–20、小控件 6–8。
字号阶梯（既有，未改）：标题 15–17、正文 13、次级 12、弱 11。

## 盘点：UI 表面与样式来源（改前偏差）

| 表面 | 样式来源 | 改前偏差 |
|---|---|---|
| 设置页 | settings.html + ui_theme 注入 | :root 默认是旧 "mist"（Apple 蓝 #0A84FF、#1D1D1F）；ui_theme 7 套是高饱和"360 风格"（青蓝 #38BDF8、荧光绿、亮紫）；CSS 散落 #2F6FED/#0A84FF 光晕、#DBEAFE 选区、橙色 DEV 徽章 |
| 对话框 ×17 | dialogs/*.html 各自 :root | 整套"钉钉风" token（#1F6BFF/#1F2329/#E5E6EB），与雾白家族接近但不同源；半径 10 |
| 待办/搜索浮层 | overlays/todo.html、search.html | 同设置页旧 mist 集（#0A84FF 等） |
| 在线笔记 | online_notes/*.html | 另一套蓝 #2F6FED/#1D4ED8 + 绿色 primary |
| DeskNote 帮助 | dialogs/desknote_help_*.html | Tailwind 灰阶 + #1D4ED8 链接 |
| MD 预览 | md_preview/theme-light.css | 钉钉文字色 #1F2329 等 |
| 待办/笔记窗口 | todo_window / notes_window（WebView 消费 ui_theme 变量） | 随 ui_theme；notes 原生文件栏另有硬编码灰 |
| 灵动岛 | dynamic_island.cpp GDI+ | 深底 (20,25,36) 接近曜石；强调是 Apple 蓝 (10,132,255)；浅色墨色 (15,23,42)/(29,29,31) |
| 时钟小部件 | clock_widget.cpp GDI+ | 同灵动岛玻璃语言，深底 (22,27,38)，强调同上 |
| Dock | dock_window.cpp GDI+ | 深玻璃 (28,34,46)→(16,20,29)，与曜石略偏 |
| TOTP 小部件 | totp_widget.cpp GDI+ | 自有灰阶 + 强调 (26,115,232)；头像色是身份色（功能） |
| Toast | toast.cpp GDI | 深底 (20,25,36) + Tailwind 蓝 (59,130,246) 可点击态 |
| 首次运行 / 布局编辑器 | first_run.cpp / layout_editor.cpp GDI | 主按钮绿色 #16A34A、蓝 #1D4ED8、灰 #EEF1F6/#C9D2DE/#1A2332，整套与家族无关 |
| 搜索窗口 / 设置窗口框 | search_window.cpp / settings_window.cpp | 窗口类背景刷 #EEF1F6/#F4F6F9 |
| 页签栏 | page_bar.cpp（跟随分区预设） | 本体已对齐；浅色墨色 (15,23,42) 与家族墨 (34,48,62) 不一致 |
| 分区本体/右键菜单 | fence_window.cpp + fence_style | 已是基准（上一轮）；同上墨色一项 |
| 宠物右键菜单 | pet_window.cpp GDI+ | 选中胶囊 #DBEAFE + #2563EB 描边（旧蓝），与家族强调不一致 |
| 分区预设 | fence_style.cpp | 基准本身，本轮未动 |

## 逐表面改了什么（全是值替换，零结构/逻辑改动）

- **ui_theme.cpp**：7 套 Palette 按上表重调；顶部注释改为 token 说明。
  id/名称/Normalize 映射未动，存量用户主题选择不受影响。
- **settings.html**：:root 默认值换成雾白家族（与新 mica 一致，宿主注入时仍以
  ui_theme 为准）；阴影 token 改家族墨色 rgba(31,46,61,…)；样式段字面量清扫：
  #0A84FF/#2F6FED 系光晕 → rgba(79,126,196,…)，#DBEAFE → var(--accent-soft)，
  #EEF2F7 发丝线 → var(--border)，#F8FAFC 次级面 → var(--card-sub)，
  DEV 徽章橙渐变 → 暮金琥珀 (#E8A33D→#C98820)，品牌 logo SVG 渐变
  #3B82F6/#60A5FA/#1D4ED8 → #8FB0E3/#A9C3E8/#4F7EC4，壁纸预览灰阶对齐家族。
  JS 里的分区 STYLE_COLORS 镜像（上一轮成果）未动；颜色选择器默认值 #183A70
  是控件初值，未动；变色龙彩虹 chip 是"跟随壁纸"的示意色，未动。
- **dialogs/*.html（17 个）**：钉钉 token 集整表映射到对话框 token（见上）；
  --radius 10px → 12px；卡片/面板 `border-radius: 10px` → 12px；
  totp_add 的扫码区浅蓝杂色（#F5F8FF/#EDF3FF/#E4EBF7 等）并入 #E7EEF7 家族；
  whitelist 危险悬停 #FEF2F2 → rgba(216,57,49,.07)。功能色 danger/warn 保留。
  文件 BOM 全部保持原样。
- **overlays/todo.html、search.html**：mist 集映射（#0A84FF→#4F7EC4 等）。
- **online_notes/*.html**：#2F6FED/#1D4ED8 系 → 家族蓝；文字/次级 → 家族墨/灰；
  未被引用的 --primary 绿值改为 #4F7EC4 保持 token 表一致。
- **desknote_help_zh/en.html、md_preview/theme-light.css**：Tailwind/钉钉灰阶
  映射到家族（链接 #4F7EC4、边框 #DCE3E9、底 #F3F6F8 等）。
- **toast.cpp**：底 → (17,20,25) 曜石；可点击边框/文字 → (122,162,247)/(147,180,249)；
  常态边框 (62,76,106) → (52,63,79)；高光 (78,96,132) → (70,84,110)；
  文字 → (238,242,247)。
- **dynamic_island.cpp / clock_widget.cpp**：深底 → (17,20,25)/(11,14,18) 与
  (26,31,38)→(17,20,25)；浅色墨 (15,23,42)/(29,29,31) → (34,48,62)；
  次级 (110,110,115) → (92,113,133)；强调蓝按深浅分叉：浅 (79,126,196) /
  深 (122,162,247)（灵动岛 accent_br 与两处 hover 填充、时钟 accent）。
- **dock_window.cpp**：玻璃渐变 → (26,31,38)→(17,20,25) 曜石原值。
- **totp_widget.cpp**：表面色对齐（深底 (26,29,36)→(26,31,38)、描边、文字、次级、
  悬停面）；accent (26,115,232) → (79,126,196)。**头像身份色与过期红未动**（功能色）。
- **first_run.cpp / layout_editor.cpp**：主按钮绿 #16A34A → #4F7EC4；
  蓝 #1D4ED8 → #4F7EC4；底 #EEF1F6 → #EDF1F4；边框 #C9D2DE → #DCE3E9；
  文字 #1A2332 → #22303E；次级 #64748B → #5C7185；桌面预览 #F4F6F9 → #F3F6F8、
  网格线 #D6DCE6 → #D9E1E8。layout_editor 中预设数据兜底色 RGB(60,70,90) 未动。
- **search_window.cpp / settings_window.cpp**：窗口类背景刷 → #EDF1F4 / #F3F6F8。
- **notes_window.cpp**：DeskNote 原生灰阶对齐（文件栏 (245,246,248)→(243,246,248)、
  边框 (226,230,236)→(220,227,233)、文字 (32,36,42)→(34,48,62)、
  次级 (120,128,140)→(92,113,133)）；其"白底写作区"设计未动。
- **page_bar.cpp / fence_window.cpp**：浅色墨 (15,23,42) → (34,48,62)（页签文字/
  悬停影、分区标签悬停影），与家族墨统一；预设参数与影子逻辑未动。
- **pet_window.cpp**：右键菜单/姿势胶囊的选中填充 (219,234,254) → (231,238,247)、
  强调描边与热态文字 (37,99,235) → (79,126,196)、墨 (31,41,55) → (34,48,62)、
  气泡发丝描边 (213,220,231) → (220,227,233)。宠物帧、粒子、动画逻辑未动。

## 未覆盖及原因

- **capture_overlay（截图/标注）**：选区与标注色是功能色（需与任意画面高对比），
  不套家族低饱和语言。
- **shell_context_menu / 系统托盘菜单**：系统原生菜单，无自绘样式。
- **update_check**：自身无颜色（复用对话框与 toast，已覆盖）。
- **snapshot_ui**：自身无颜色（复用 snapshot.html，已覆盖）。
- **brand_mark**：颜色由程序化调色（壁纸取色）生成，无硬编码色板。
- **md_preview 的 vendor 与 wysiwyg 编辑器内部**：第三方/编辑器画布，未动。
- **help_manual_chapters.html**：无自有色板（继承宿主），无需改。
- **深色对话框**：对话框宿主目前只有浅色形态，本轮只对齐浅色 token；
  若将来做深色对话框，直接取曜石 token 表。
- **ui_theme 主题名文案**（"360经典…"等）与主题增删：属文案/功能，不在本轮范围；
  幻夜紫在 UI 主题里保留（仅去饱和），与分区预设砍紫是两个独立系统。

## 验证

- 全部 HTML：与 HEAD 对比 `id=`/`class=` 集合**零差异**（桥接名、钩子未改名）；
  标签计数与 HEAD 一致（settings.html 的 `<option>` 差异来自上一轮已批准的
  分区改版，非本轮）。
- 全部改动过的 .cpp：括号配平与 HEAD 同差值（notes_window/fence_window 的
  计数差为原文字符串/注释假象，改前改后一致）。
- git diff 通读：本轮改动均为颜色/半径/阴影**值**替换，无逻辑、文案、结构变更；
  与上一轮未提交的分区改版（fence_style/fence_window 影子/settings chips/
  app.cpp）共存，未回退未重复。
- **未做 Windows 编译与实机验证**：需在 Windows 跑 `native/build.bat` 后逐页看
  设置页（7 套主题各切一遍）、各对话框、灵动岛/时钟/Dock 深浅两态、TOTP 小部件、
  首次运行与布局编辑器、宠物右键菜单，确认观感与对比度。
