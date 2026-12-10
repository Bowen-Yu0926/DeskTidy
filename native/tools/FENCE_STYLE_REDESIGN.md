# 分区预设样式重做落地记录（2026-12-10）

设计规格：`~/workspace/desktidy_fence_mockup/mockup.html`（用户已批准：六套新预设全留，
极光绿、幻夜紫砍掉）。本记录对应提交前的未提交改动，未做 Windows 编译验证。

## 新预设参数表（fence_style.cpp kPresets）

渐变映射约定：预设 `background` 取效果图双色标的**下止点**；PresentLayered 的竖向
渐变把上缘提亮（深色 +12/+16、浅色 +5）并 alpha +14、下缘 alpha −10，渲染两端
近似效果图双止点。alpha 为面板填充不透明度（/255）。

| id | 名称 | bg（下止点） | 效果图上止点 | accent | title | alpha | 半径 | 明暗 |
|---|---|---|---|---|---|---|---|---|
| obsidian | 曜石 | #111419 | #1A1F26 | #7AA2F7 | #EEF2F7 | 179 (70%) | 20 | 深 |
| navy | 深海 | #0A1A28 | #102638 | #38BDF8 | #EAF4FF | 179 (70%) | 20 | 深 |
| mica | 雾白 | #F3F6F8 | #FAFCFE | #4F7EC4 | #22303E | 158 (62%) | 20 | 浅 |
| celadon | 青瓷 | #D6E9E0 | #E9F4EF | #0E7C6B | #14382F | 148 (58%) | 20 | 浅 |
| sunset | 暮金 | #1D1510 | #2B2018 | #E8A33D | #FDF3E3 | 179 (70%) | 20 | 深 |
| slate | 静谧灰 | #202834（未动） | — | #94A3B8（未动） | #F8FAFC（未动） | 160（116→160） | 18（未动） | 深 |
| liquid_glass | 琉璃 | #FFFFFF | — | #3D7EA6 | #1D2B38 | 41 (16%) | 22 | 浅 |
| chameleon | 跟随壁纸 | 运行时采样合成（未动） | — | — | — | 150/165（未动） | 13（未动） | 随壁纸 |

琉璃的填充走 PresentLayered 的 liquid 支路：填充 alpha 改为直接取预设/覆盖值
（上 41 → 下 ≈18），不再写死 30/10；其描边/顶部镜面带/分隔线保持原玻璃画法。

## style_id 迁移映射（NormalizeFenceStyleId，旧布局零错位）

style_id 是字符串且所有加载路径（layout 同步、App 设置、FenceWindow::Create）
都过 Normalize，映射在加载时生效，不改存量文件：

| 旧 id | 去向 | 说明 |
|---|---|---|
| obsidian / navy / mica / sunset / slate / liquid_glass | 原 id | 原地重做（mica=雾白、sunset=暮金、liquid_glass=琉璃） |
| aurora（极光绿，已砍） | celadon（青瓷） | 同为绿色系接替槽位 |
| midnight（幻夜紫，已砍） | obsidian（曜石） | 回退默认款 |
| rose（暮色红，已砍） | sunset（暮金） | 暮金即落霞金+暮色红合并款 |
| matcha / mint | celadon | 原指向 aurora，随之迁移 |
| lavender / purple | obsidian | 原指向 midnight，随之迁移 |
| red / crimson | sunset | 原指向 rose，随之迁移 |
| 其余历史别名（glass/sky/dark/latte/mist/gray…） | 不变 | — |

连带：`App` 推送设置页时对 page_bar_style 也做 Normalize（app.cpp），存量
page_bar_style=aurora 等旧值在设置页显示为映射后的新款而非空白。

## 标签页与文字（fence_window.cpp Paint）

- 删除琉璃的全部白玻璃特例（标题白字、tab 白填充、图标白字、选中白框）：
  琉璃改为浅色契约后统一走 light 分支——标题/图标文字用 preset title 色
  （#1D2B38），选中 chrome 用强调色 #3D7EA6。
- 选中 tab 两套语言：浅色 = 近白胶囊（alpha 240→215）+ 强调色描边 +
  底部 2px 强调色圆头亮条 + 深色字；深色 = 强调色低饱和填充
  （混白 3:2、alpha 95→70，本次由旧的 115/75 调低到效果图档位）+ 亮条 + 近白字。
- 单标题保持裸文字居中，颜色用各预设 title 色（未动结构）。

## 投影（新能力，fence_window.cpp SyncShadow 一族）

- 每个 fence 配一个兄弟影子窗口：`WS_POPUP` + `WS_EX_TOOLWINDOW |
  WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT`（点击穿透），
  DefWindowProc，不改 fence 自身任何几何/命中/渲染路径。
- 表面 = fence 尺寸 + 四周外扩 24px@96dpi（S() 缩放），剪影下移 6px；
  圆角与 fence 的有效半径一致（同一 radius 计算：单分区覆盖 > 全局覆盖 > 预设）。
- 渲染：GDI+ 在清空的 DIB 上画白色圆角剪影 → 提取 alpha 面 → 两遍可分离
  box blur（半径 S(9)）→ 按峰值 alpha 写回预乘颜色。浅色预设
  rgb(31,46,61) 峰值 40；深色预设 rgb(0,0,0) 峰值 90。
- 跟随：单一同步点 `SyncShadow()`，由 WM_WINDOWPOSCHANGED（拖动/实时缩放/
  折叠/分页几何/z-order 提升全走这里）、PresentLayered 末尾、BlitLayerAtAlpha
  （idle fade 常量 alpha 同步）、Show/Hide/HideTransient 调用；
  WM_DESTROY 与 Destroy() 双路销毁。
- z-order：影子先经 AttachOverlayToDesktop 坐到与 fence 相同的桌面层
  owner 组，再 SetWindowPos(insert-after = fence hwnd) 恒贴 fence 正下方。
- 性能：位图仅在尺寸/半径/明暗 key 变化时重渲染；纯移动只 SetWindowPos
  （已呈现的分层表面随窗口走，不重传 ULW）；fade 只在 alpha 变化时重传。
- 折叠态：fence 高变为 44px，影子按窗口实际矩形自动跟随。

## 背景模糊可行性结论（本轮未实现）

- **DWM Accent 路线不可行**：`SetWindowCompositionAttribute(ACCENT_ENABLE_BLURBEHIND)`
  的模糊作用于窗口的客户区背景合成，与 ULW 逐像素 alpha 是互斥的呈现模型；
  fence 靠 ULW 才能有圆角异形 + 逐像素透明，切 Accent 会失去面板形状与
  描边高光。Fences 7 的 Mica 亦非 Accent 模糊，是自绘材质。
- **截屏采样模糊路线代价过高**：需在每次移动/缩放/壁纸变化/下方窗口变化时
  截取 fence 矩形下方的桌面像素再模糊合成。问题：① 截屏会拍到 fence 自身
  与其他 fence（需先隐藏自己再截，产生闪烁与时序竞态）；② 桌面层窗口
  （壁纸 WorkerW、图标 DefView、其他挂件）合成顺序使“下方像素”难以精确
  取得；③ 拖动时逐帧截屏+模糊与现有“全量 Paint 已是热点”的性能预算冲突。
- **结论**：维持现有渐变 + 高光模拟；真模糊若要做，应单独立项评估
  「截屏模糊 + 移动节流 + 自隐藏采样」方案，不在本轮预设落地范围内。

## 同步更新的其他文件

- `native/assets/settings/settings.html`：STYLE_COLORS 换成新 8 键
  （obsidian/navy/mica/celadon/sunset/slate/liquid_glass/chameleon）与新
  色值/名称；页签颜色 select 同步（删 aurora/midnight/rose、加 celadon）。
  注：`UI_THEME_NAMES` 是 ui_theme.cpp 全局 UI 主题的镜像（含其自己的
  极光绿/幻夜紫），与分区预设无关，**未动**。
- `native/src/app.cpp`：PushExtensionSettings 对 page_bar_style 加 Normalize。
- 右键菜单/设置 chips/layout 编辑器/分页条的预设列表全部由
  `AllFenceStyles()` 动态生成，随预设表自动更新，无需逐处改。

## 回归点（代码级核对，未做 Windows 编译/实机验证）

- ApplyStyle 路径不变：切换预设即时 Present；自定义颜色仍只覆盖 bg+accent；
  title/alpha/radius/light 仍取预设；全局 glass 滑杆（半径/不透明度/高光）
  仍在 Present 中生效，影子半径跟随同一有效半径。
- idle fade：影子以同一 fade_alpha_ 做 ULW 常量 alpha，同步变淡；
  Hide() 复位 fade 的既有行为不变。
- chameleon 的 light 标志随壁纸明暗切换，影子明暗 key 含 light 标志，
  切换时自动重渲染。
