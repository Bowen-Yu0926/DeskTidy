# BATCH8 — 第四个角色「蕉蕉」(jiaojiao) 新增（2026-12-10）

用户点名要小黄人宠物自用；生成工具拒绝复刻现成动画角色，最终定妆为
原创黄色胶囊吉祥物「蕉蕉」（`style_pilot/capsule_pilot_v3.png`：黄铜飞行员
护目镜、牛仔蓝背带裤+星星徽章、奶油内搭、香蕉叶呆毛、虎牙雀斑脸、
锈橙手套陶土鞋；v1 太原创 → v2 完全收敛被拦截 → v3 中间路线定稿）。
角色 id `jiaojiao`，扫目录自动发现，无注册代码。**未提交，未经
Windows build.bat 实机验证。**

## 本轮进度：6/7 段（trash 次轮补）

本轮视频生成额度内完成 6 段；**trash 未生成**——运行时接入已先行
落地（见下），次轮生成 trash 视频时人物段必须把"双手释放纸团"落在
**cel 40**（60ms/cel → 出手 2.40s，与 pet_window.cpp 的锚点常量一致）。
表演口径已定：沿用 voyage 式纸团抛投（原案"塞进胸口袋"与纸团飞出
轨迹冲突，按任务回退条款采用标准抛投）。

## 资产（紧凑画布，BATCH7 规范）

生产脚本 `~/petv3_work/jiaojiao_build.py`（+ `jiaojiao_fix_enter.py`），
记录 `~/petv3_work/segments_jiaojiao.json`。统一 scale **S=0.5192**
（idle 源中位高 703px → 画布 365px 锚定），并集 bbox + 5% 边距、
基线 8px。源视频均为 1152×768 横版（定妆图为横图，生成未出竖版；
管线不受影响）。

| pose | 帧数 | 源段（15fps) | 画布 | 人物中位高 | 播放 |
|---|---|---|---|---|---|
| idle | 30 | 60–89 站立摇摆（开头挥手段弃） | 287×407 | 365.0 | 66ms ping-pong ≈3.9s |
| enter | 26 | **63–88** 落地→收势（见下） | 314×423 | 345.0 | 48ms ≈1.25s |
| pet | 48 | 55–102 手离开后的陶醉摇摆 | 324×411 | 364.2 | 52ms ≈2.50s |
| hold | 36 | 44–79 拎叶悬空摇摆 | 365×426 | 375.1 | 66ms ping-pong |
| fall | 66 | 12–57 + 98–117 拼接 | 563×427 | 265.6* | 52ms ≈3.43s |
| wait | 33 | 36–68 抱香蕉贴脸蹭 | 331×403 | 359.3 | 66ms ping-pong |

*fall 中位高含横躺翻滚帧，不可与站立比。另装 base 图
jiaojiao_idle/hold/fall.png（各包首帧，设置页角色卡封面用 idle base）。

选段说明：
- **enter 改选段**：原 20–45 窗口的跳跃顶点冲出源画面顶部（源帧
  24–30、53–62 的 alpha y0=0，头部被源视频裁掉，不可恢复），且
  f23 有运动模糊。改用 63–88 的"下落→落地蹲→收势→挥手"窗口，
  无裁切无模糊。**勿按 jiaojiao_build.py 旧注释回退**（脚本内已
  同步改段并注明）。
- **pet 弃真手**：源视频前段有一只真人手入画摸头（提示词禁手未
  生效），手与头接触会连通成前景无法靠分量清理；改取手离开后的
  55–102 陶醉摇摆段，表演完整且无手。
- **hold 保留手指**：捏叶的手指在帧内是"拎叶"梗的一部分（与人物
  连通、本就是设计表演），整段保留；运行时 PoseSkipsMotion 已
  让 hold 不叠加 bob/sway，不会与手指打架。
- **fall 拼接**：源片中段有约 40 帧静坐眩晕、末段人物走近镜头
  （高度 700→764 的推近）。取 12–57（腾空翻滚→砸地→眩晕坐起）
  + 98–117（颓坐→撑起→站直拍裤），两段坐姿高度一致（≈624)，
  拼接点不可见；末帧为站立躬身收势，运行时 crossfade 回 idle。

## 代码接入（pet_window.cpp / pet_lines.cpp / settings.html)

1. `FrameIntervalMs()`: 新增 `jj` 并入 v3 家族——wait 66 / hold 66 /
   trash 60 / pet 52 / idle 66ms(enter 全角色 48ms 不变）。
2. `AdvanceFrames()` fall 的 v3 一镜到底门控加 jiaojiao（不加会
   定格 cel 0——FrameIntervalMs 之外的第二处门控，易漏）。
3. `PoseSkipsMotion()`: jiaojiao 与 hoodie 同口径（wait/hold/fall/
   dizzy/trash 不叠加运行时运动）。
4. 右键面板 `char_glyph`: jiaojiao → 「蕉」。
5. trash 锚点：`trash_launch_s_` 链加 jiaojiao 分支 **2.40f**
   (cel 40 × 60ms）；`StampOverlayProps` 纸团分支由 voyage 独占
   改为 voyage || jiaojiao（同轨迹参数）。
6. `pet_lines.cpp`: 新增 `JiaojiaoLine` 分支（pet/wake/wait/hold/
   fall/trash 各 2–3 句，中文为主、偶蹦 "Banana!"）+ 分发。
7. `settings.html` PET_META 加 jiaojiao（name「蕉蕉」+ blurb)。
8. `build_frames.py` JOBS 加 6 条 jiaojiao 记录行（仅记录、防回归，
   附"勿走 process/pick_window 重跑"警告，与 voyage_fall 同例）。
粒子沿用默认爱心，未另做。

## 自检（本轮已跑）

- Loader 模拟：4 角色 × 27 个已装包帧数/序号 0..n−1 全部一致
  （既有 21 包未动、数字与 BATCH7 收尾自检吻合）；jiaojiao 缺
  trash 一包（次轮补，loader 按 HasPose 自动隐藏对应入口）。
- 边缘检查（jiaojiao 6 包）：实心阈值（>100）与低阈值（>25）下
  L/R/T 触边均为 **0**；最小边距 L≥13 / R≥13 / T≥19px。
- 常数因子：char_scale_factor = 220 ÷ 407 = **0.5405**（运行时
  LoadPosePacks 自动算，与三角色 0.55 一带同量级，无异常）。
- 接触表：sheet_jiaojiao_{idle,enter,pet,hold,fall,wait}_{dark,
  light}.jpg 已逐张目检（抠图干净、无残影、表演可读）。
- 括号配平：pet_window.cpp / pet_lines.cpp 三类括号全平衡；
  git diff 通读：改动仅限上述代码文件 + 本记录 + JOBS 记录行
  （另 videos/ 下生成句柄 json 为工具自动更新）。

## trash 补齐（次轮，2026-12-10）

- trash 视频已生成并安装：生产脚本 `~/petv3_work/jiaojiao_trash_
  build.py`，同 S=0.5192、同紧凑画布口径。选段 = 15fps 抽帧
  **42..88（47 帧）**：揉纸团预备 → 举手抛投 → 双手张开收势；
  **释放落在 cel 40**（源帧 82：纸团刚离指尖、双手张开），
  40×60ms=2.40s 与运行时锚点严丝合缝。源片是"抛起再接住"的
  循环动作，靠选段 + cel≥41 的 `clean_alpha(largest_only=True)`
  （hoodie/voyage trash 同款约定）把回落的帧内纸团去掉，飞行
  由运行时 prop_ball 接管，cel 41 起双手空空跟随动作干净。
- 画布 **310×395**，人物中位高 347.9（低头揉团段占比高，不与
  站立包直比；scale 锚定不变）。base 图 jiaojiao_trash.png 已装。
- 自检：接触表 sheet_jiaojiao_trash_{dark,light}.jpg 已目检
  （抠图干净、cel 40 出手可读、41 起无球）；双阈值（>100/>25）
  边缘检查 L/R/T/B 触边均为 **0**（最小边距 L≥13 / R≥14 /
  T≥18px）；loader 模拟复核 4 角色共 **28 包**帧数/序号全部
  一致（jiaojiao 7 包齐全）；build_frames.py JOBS 已补 trash
  记录行并更新注释。

## 待办

- Windows build.bat 编译 + 实机：角色切换菜单出现「蕉」、设置页
  角色卡封面、拎叶拖拽、fall 落地恢复、wait 抱香蕉循环、摸摸
  台词气泡、trash 拖文件删文件全程（纸团 2.40s 出手对位）。
