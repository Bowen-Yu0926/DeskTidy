# DeskNote 样式整体优化（DESKNOTE_STYLE_PASS）

日期：2026-12-10。范围：**只改样式值，不改行为、文案、功能**。基准 = APP_STYLE_PASS.md
的家族 token（雾白/曜石两系：底 #F3F6F8/#161A20、卡 #FFFFFF/#1A1F26、墨 #22303E/#EEF2F7、
次级 #5C7185/#9AA7B5、弱 #8494A3、描边 #D9E1E8/#262D37、强调 #4F7EC4/#7AA2F7、
强调软底 #E7EEF7、圆角阶梯 卡片 12–14 / 小控件 6–8、阴影墨 rgba(31,46,61,…)）。
本轮**未写 settings.html**（并行任务在改其扩展区）；DeskNote 在设置页的专属小节列为后续项（见末尾）。

## 盘点：DeskNote 表面与样式来源

| 表面 | 位置 | 改前状态 |
|---|---|---|
| 便签主窗口（原生） | src/notes_window.cpp（16k 行）：顶部笔记标签片 PaintTabBar、字形 DrawTab*Glyph、左侧文件树 NM_CUSTOMDRAW、侧栏自绘按钮 WM_DRAWITEM、账号条、编辑器装订线 gutter、搜索框底板 | 调色板成员（content/card/rail/text/muted/border）上一轮已对齐；但标签片/字形/树选中态仍散落旧蓝 #2563EB/#60A5FA/#2F6FED 与 slate 灰（100,116,139 等） |
| 在线笔记窗口框 | src/online_notes_window.cpp | 两个窗口背景刷仍是旧值 #EEF1F6/#F4F6F9（上一轮同类窗口已改，这两个漏网） |
| 在线笔记页 | assets/online_notes/online_notes.html | 上一轮只映射颜色；行卡片半径 10、阴影墨为旧 (15,23,42)、悬停无阴影加深、chip/按钮悬停底是淡紫 rgba(224,231,255,…) |
| 笔记库页 | assets/online_notes/notes_library.html | 同上；另有本地行 slate 色、云图标旧蓝阴影、右键菜单半径 8 + 旧墨阴影、危险项 #b91c1c |
| WYSIWYG 编辑器 | assets/md_preview/wysiwyg_native.html 的 `<style>`（1503 行，Milkdown/Crepe 覆盖层） | 整套钉钉色板（#1F2329/#646A73/#1F6BFF/#EBF2FF…）+ slate/tailwind 灰；深色主题是 VS Code 灰（#1E1E1E/#252830…），与曜石无关 |
| MD 预览 | assets/md_preview/theme-light.css + viewer_native.html | 上一轮映射过一轮，仍残留钉钉灰（#646A73/#F6F8FA/#94A3B8…）、表头蓝渐变、深色 #1E1E1E 系 |
| 查找对话框 | assets/dialogs/notes_find.html | 已核查：:root 与对话框 token 逐项一致，本轮无需改 |
| 帮助页 | assets/dialogs/desknote_help_zh/en.html | 上一轮已对齐，本轮未动 |
| 编辑器 vendor | md_preview/vendor/toastui-editor.min.css、desknote-editor.css（ProseMirror 基础层，实为第三方基础样式） | 第三方，未动（编辑器外观由 wysiwyg_native.html 的覆盖层决定） |
| notes_library.cpp / notes_webview.cpp / desknote_help.cpp / desknote_main.cpp | — | grep 无硬编码颜色（数据/宿主层），未动 |

## 逐表面改动（全部为值替换）

### notes_window.cpp（原生便签窗口）
- **标签片三态分明**：云笔记片——选中填充 → 强调软底 (231,238,247)、悬停 → (242,246,250)、
  描边与左侧色条 → 家族强调 (79,126,196)（原 #60A5FA/#2F6FED）；本地片——**选中改强调色
  发丝描边** (79,126,196)（原灰 (180,188,200)）、悬停描边 → #C3CFDA (195,207,218)、
  静置描边 → 描边 token (217,225,232)、静置填充 → 卡面白；片上图钉/锁/关闭的悬停热板 →
  强调软底 (231,238,247)；新建按钮静置/悬停填充 → rail (243,246,248)/强调软底。
- **字形**：云朵——按下态 (79,126,196)、静置 (143,176,227)（家族浅蓝）、填充换强调软底；
  文档/锁——slate (100,116,139)/(148,163,184) → 次级 (92,113,133)/弱 (132,148,163)；
  未保存圆点 → 一级墨 (34,48,62)；已保存对勾 → 青瓷强调 (14,124,107)（家族色点）。
- **文字三级**：标签静置文字 (72,80,92) → 次级 (92,113,133)；关闭 × 静置 (168,174,184) → 弱
  (132,148,163)；装订线行号回退色同弱。
- **侧栏**：文件树选中底 → 强调软底 RGB(231,238,247)（原灰 (220,227,233)，注释同步改为
  "Family accent-soft selection"）、悬停底 → (237,241,244)；云同步小字形 → 强调；
  自绘按钮三态填充 → 按下 #DCE3E9 / 悬停 #EDF1F4 / 静置 #F8FAFB、描边 → (217,225,232)；
  账号条登录态文字 #2F6FED → 强调 RGB(79,126,196)；搜索框底板描边 → (217,225,232)。
- 标签片圆角现为 9px（小控件阶梯 6–8 与卡片 12 之间）：本轮未动几何，仅记录。

### online_notes_window.cpp
- 两个窗口背景刷 → #EDF1F4 / #F3F6F8（与 search/settings 窗口框上一轮的取值一致）。

### online_notes.html / notes_library.html（列表卡片）
- 新增 --shadow-md token；阴影墨 (15,23,42) → (31,46,61)。
- 行卡片：半径 10 → **12**、静置描边 #C3D6EC → #C3CFDA、左侧色条静置 → #E7EEF7、
  **悬停加深阴影**（box-shadow → --shadow-md）+ 0.15s 过渡；三态（静置/悬停/选中）区分度保持
  并全部落到家族色。
- 笔记库本地行：色条/描边/悬停 → #D9E1E8 / #8494A3 / #5C7185；云图标阴影与悬停底旧蓝 →
  家族强调 rgba；"本地"小节标题 → 次级墨；右键菜单半径 8 → **12**、阴影换对话框 token
  （含 1px 墨色发丝环）；菜单危险项 → 家族 danger #D83931 + rgba(216,57,49,.07) 悬停底。
- 在线笔记页：chip 与工具按钮悬停底淡紫 rgba(224,231,255,…) → 强调软底系 rgba(231,238,247,…)；
  云徽章底 #DCE9F5 → #E7EEF7。

### wysiwyg_native.html（编辑器，仅 `<style>` 区，脚本外零改动已验证）
- **Crepe token**：浅色 on-surface → #22303E、variant → #5C7185、primary → **#4F7EC4**、
  outline → #D9E1E8、surface → #F3F6F8、surface-low/hover → #EDF1F4、selected → #E7EEF7；
  深色整套换曜石：底 #161A20、卡 #1A1F26、次级面 #141920、墨 #EEF2F7、次级 #9AA7B5、
  描边 #262D37、primary → #7AA2F7、selected → #212C3E。
- **工具栏**：按钮悬停底 → #EDF1F4（深 #1A1F26）、激活底 #EBF2FF → #E7EEF7（深 rgba(122,162,247,.18)）、
  图标 #4E5969 → #5C7185、激活图标 #1F6BFF → #4F7EC4（深 #7AA2F7）；标题下拉面板半径 10 → **12**、
  阴影墨换 (31,46,61)、选项激活 → 强调软底 + 强调字；分隔线 → #D9E1E8；tooltip 底 → 曜石 rgba(17,20,25,.92)。
- **编辑区**：正文色 → #22303E（深 #EEF2F7）、光标/虚拟光标 #1F6BFF → #4F7EC4（深 #7AA2F7）、
  行高 1.72 与内边距 24/36 原已与预览一致未动；加载骨架 #EEF1F5 → #EDF1F4（深 #1A1F26）。
- **块元素**：引用卡片底 → #F3F6F8、左条 → #8494A3（深 #4F7EC4）；行内代码底 → #EDF1F4、
  红字 → 家族 danger #D83931；代码块底 → #F3F6F8 / 深 #141920、描边 → #DCE3E9 / #262D37、
  工具按钮三态 → 家族灰阶；表格描边 → #DCE3E9、表头渐变 → #F3F6F8→#E7EEF7 + #A9C3E8 底线
  （深色同理换曜石面 + #4F7EC4）；链接 #3370FF → #4F7EC4；图片占位虚线/上传字旧蓝 → 家族强调；
  图片插入浮层与表格浮动条：半径/阴影/按钮（主按钮 #1F6BFF → #4F7EC4、hover → #3D68AC）全套对齐；
  滚动条拇指 → rgba(92,113,133,…)（深 rgba(154,167,181,…)），与全站细滚动条同墨。
- **未动**：GitHub 语法高亮色（--cm-kw/#CF222E 等，功能色）、深色 danger 浅红 #F87171/
  #FF8F85（深色功能色对）、灯箱遮罩（功能性暗幕）。

### theme-light.css（MD 预览）
- 浅色：h6/引用文字 → #5C7185、代码底 → #EDF1F4、pre 底 → #F3F6F8、引用左条 → #8494A3、
  表格描边 → #DCE3E9、表头渐变/底线/字 → 家族（同编辑器）、链接 → #4F7EC4、hr → #D9E1E8。
- 深色：底 #1E1E1E → **#161A20**、正文 → #EEF2F7、引用/代码/toc 面 → #1A1F26 系、
  描边 → #262D37、链接 → #7AA2F7、表头底线 → #4F7EC4。与编辑器深色主题同语言。

## 未覆盖 / 后续项

- **DeskNote 在 settings.html 里的专属小节**：本轮按并行作业约束只读未写，列为后续项，
  待扩展区改造落定后单独对齐（预计只是消费同一套 ui_theme 变量，大概率已随上一轮生效）。
- **原生滚动条**：便签窗口编辑区是系统 RICHEDIT、侧栏是系统 TreeView，无自绘滚动条可调；
  在线笔记/笔记库列表用 WebView 默认滚动条（原 CSS 即未定制），未新增定制以免与宿主行为冲突。
- **系统右键菜单**（笔记库原生菜单、编辑器系统菜单）：系统原生绘制，无自绘样式。
- **空态**：笔记库 #empty 与侧栏空树均走 muted/rail 既有 token，已在家族内，无额外改动。

## 验证

- wysiwyg_native.html：`<style>` 区外内容与改前**逐字节一致**（脚本断言）；旧色值
  （#1F6BFF/#1F2329/#646A73/#EBF2FF/#3370FF/#60A5FA/#1E1E1E/rgba(15,23,42,…)）计数清零；
  `{`/`}` 配平 789/789；id/class 集合与改前一致。
- online_notes.html / notes_library.html / theme-light.css：id/class 集合与本轮前备份零差异；
  标签计数（div/button/input/span/style/script）逐项一致。
- notes_window.cpp：括号/圆括号计数与 HEAD **完全相同**（3458/3457、11046/11053，
  差值均为原文假象）；online_notes_window.cpp 配平 288/288、730/730。
- git diff 通读：本轮 6 个文件（notes_window.cpp、online_notes_window.cpp、
  wysiwyg_native.html、theme-light.css、online_notes.html、notes_library.html），
  均为颜色/半径/阴影/过渡**值**替换；**未碰 settings.html**、未碰扩展区、未回退前两批改动。
- **未做 Windows 编译与实机验证**：需在 Windows 跑 `native/build.bat` 后逐面看——
  便签窗口标签片三态与侧栏树选中、在线笔记/笔记库行卡片悬停、编辑器浅/深两主题
  （工具栏激活态、标题下拉、代码块、表格）、MD 预览深色，确认观感与对比度。
