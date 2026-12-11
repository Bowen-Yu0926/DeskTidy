# BATCH9 — 新三角色（黑猫 / 哲学家 / 绿色机甲）顺序生产

三角色顺序生产：黑猫 7 包齐了才开哲学家，哲学家齐了才开绿色机甲（水晶团已排除，不生产）。
**全部未提交**（叠加在晚间大批未提交改动之上），**未经 Windows
build.bat 编译/实机验证**。后续角色在本文件续写。

## 1/3 黑猫「墨墨」(blackcat) — 7/7 包齐（trash 已于次轮补齐）

参考图最左侧黑猫（哑光黑、黄大眼、粉耳内、粉鼻、抱臂傲娇、短腿圆身），
裁图 `style_pilot/blackcat_ref_crop.png`，定妆图
`style_pilot/blackcat_pilot.png`（补全长尾，bright 3D vinyl-toy）。
角色 id `blackcat`，显示名「墨墨」，右键 glyph「猫」，扫目录自动发现。
**本轮视频额度上限 6 条**，已用满（idle/enter/pet/hold/fall/wait 各 1）；
**trash 当轮未生成**——运行时接入先行落地，释放锚点定为 **cel 34**
（60ms/cel → 出手 2.04s），cel ≥35 用 `clean_alpha(largest_only=True)`
清帧内纸团、运行时 prop_ball 接管飞行。**次轮已按此锚点补齐 trash
（见文末「trash 补齐」），黑猫 7/7 齐。**

### 资产（紧凑画布，BATCH7/8 规范）

生产脚本 `~/petv3_work/blackcat_build.py`（+ `blackcat_fix_enter.py`、
`blackcat_fix_hold.py`），记录 `~/petv3_work/segments_blackcat.json`。
统一 scale **S=0.3950**（idle 源中位高 924px → 365px 锚定），并集
bbox + 5% 边距、基线 8px。源视频 640×1168 竖版 15fps 抽帧。

| pose | 帧数 | 源段（15fps） | 画布 | 人物中位高 | 播放 |
|---|---|---|---|---|---|
| idle | 30 | pet 片 115–144 抱臂收势+眨眼（见下） | 218×393 | 365.0 | 66ms ping-pong ≈3.9s |
| enter | 26 | enter 片 18–43 跳弧→落地→站定 | 335×492 | 364.0* | 48ms ≈1.25s |
| pet | 48 | pet 片 0–6 + 20–60 抱臂→压耳呼噜蹭 | 279×388 | 336.6 | 52ms ≈2.50s |
| hold | 36 | hold 片 84–119 拎后颈皮悬空摇摆 | 260×475 | 432.9† | 66ms ping-pong |
| fall | 66 | fall 片 8–11 + 18–49 + 68–97 拼接 | 279×453 | 289.6‡ | 52ms ≈3.43s |
| wait | 33 | wait 片 112–144 舔爪洗脸→坐下慢眨眼 | 279×410 | 351.6 | 66ms ping-pong |
| trash | 47 | trash 片拼接（见下）一爪拍飞纸团 | 279×403 | 358.7 | 60ms ≈2.82s |

\* enter 源片取景比 idle 小约 22%（站立高 285 vs 364），cel 整体
×1.277 重缩放对齐站立高（S_enter=0.504），否则切姿势明显缩水。
† hold 含手指+拉长身体，不与站立比。‡ fall 含坐姿段，不与站立比。
另装 base 图 blackcat_idle/hold/fall.png（各包首帧，设置页封面用
idle base）；trash base 已随 trash 包补装。

选段说明：
- **idle 借 pet 片尾**：idle 源片取景太紧，脚掌与尾巴尖被源画面
  边缘裁掉（全段如此，不可恢复）；改用 pet 片 115–144 的抱臂收势段
  （脚尾完整、抱臂眯眼、含一次眨眼），idle 源视频弃用。
- **pet 弃真手**：源片 7–19 帧有真人手入画摸头（提示词禁手未生效），
  选段跳过：0–6 抱臂傲娇 → 20 起耳朵压平、闭眼呼噜蹭、踩奶。
- **hold 手指闪烁修复**：拎后颈皮的手指保留为梗，但 u2net 对浅色
  手指 alpha 间歇丢失（手指逐帧闪现/消失）；`blackcat_fix_hold.py`
  把顶部肤粉色掩码并入 alpha 后重建，36 cel 手指全程稳定。
- **fall 拼接**：8–11 腾空翻身 → 跳过 12–17 落地切耳帧 → 18–49
  四脚落地坐定眨眼 → 68–97 抖毛转身抱臂坐好装没事。已知小瑕疵：
  cel 0 头顶贴源画面上沿（掉入感，52ms 一闪）；cel 48–50 转身时
  头部右侧贴源画面右沿。wait 个别 cel 尾巴边有少量灰残（cel 7/15）。

### 代码接入（pet_window.cpp / pet_lines.cpp / settings.html）

1. `FrameIntervalMs()`: 新增 `bc` 并入 v3 家族——wait 66 / hold 66 /
   trash 60 / pet 52 / idle 66ms（enter 全角色 48ms、fall 在
   AdvanceFrames 52ms 不变）。
2. `AdvanceFrames()` fall 的 v3 一镜到底门控加 blackcat。
3. `PoseSkipsMotion()`: blackcat 与 hoodie 同口径（wait/hold/fall/
   dizzy/trash 不叠加运行时 bob/sway）。
4. 右键面板 `char_glyph`: blackcat → 「猫」。
5. trash 锚点：`trash_launch_s_` 链加 blackcat 分支 **2.04f**
   （cel 34 × 60ms）；`StampOverlayProps` 纸团分支改为
   voyage || jiaojiao || blackcat（同轨迹参数）。
6. `pet_lines.cpp`: 新增 `BlackcatLine`（pet/wake/wait/hold/fall/
   trash 各 2–3 句傲娇短句）+ 分发。
7. `settings.html` PET_META 加 blackcat（name「墨墨」+ blurb，
   最小增量，未动晚间大批改动）。
8. `build_frames.py` JOBS 加 6 条 blackcat 记录行（仅记录、防回归，
   附"勿走 process/pick_window 重跑"警告）。
粒子沿用默认爱心，未另做。

### 自检（本轮已跑）

- Loader 模拟：5 角色共 **34 包**帧数/序号 0..n−1 全部一致
  （既有 28 包未动）；blackcat 6 包齐、缺 trash（次轮补）。
- 边缘检查（blackcat 6 包）：实心阈值（>100）与低阈值（>25）下
  L/R/T/B 触边均为 **0**；最小边距 L≥10 / R≥10 / T≥18px。
- 常数因子：char_scale_factor = 220 ÷ 393 = **0.5598**（与既有
  角色 0.54–0.56 同量级）。
- 接触表：sheet_blackcat_{idle,enter,pet,hold,fall,wait}_{dark,
  light}.jpg 已逐张目检（抠图干净、表演可读；hold 手指修复后
  复检稳定）。
- 括号配平：pet_lines.cpp 三类括号全平衡；pet_window.cpp 的
  括号计数差（`(` 3811 vs `)` 3812、`[` 236 vs `]` 235）来自
  晚间大批未提交改动（HEAD 时全平衡），非本轮 blackcat 增量引入，
  待晚间批次自检时一并确认。
- git diff 通读：本轮增量仅限上述代码文件 + 本记录 + JOBS 记录行
  + blackcat 资产/接触表/定妆图（源视频被 .gitignore 排除，
  仅本地保留）；晚间 61 文件改动全部保留未还原。

### trash 补齐（次轮，2026-12-10）

- trash 视频已生成 1 条（640×1168 竖版，与既有黑猫源片同规格；
  站立高约 920px 与 idle 中位 924px 一致，**不重归一化**，同
  S=0.3950、同紧凑画布口径），生产脚本
  `~/petv3_work/blackcat_trash_build.py`，记录已写入
  `segments_blackcat.json` 的 trash 项。47 cel、60ms、画布
  **279×403**、人物中位高 358.7（含蹲伏段，不与站立包直比），
  base 图 blackcat_trash.png 已装，build_frames.py JOBS 已补
  blackcat_trash 记录行并更新注释。
- 选段为拼接（15fps 索引）：0–21 抱臂瞥纸团→松爪探身；
  66/68/70/72/74 蹲伏蓄势（stride 2）；75–76 一爪拍中纸团→
  顺势收爪（纸团被拢到胸前）；88–92 抱持→站起、纸团回到爪边
  （76→88 姿势吻合，跳过 77–87 静止抱持）；**93 = cel 34 释放**
  （爪子一 flick，纸团已离爪，帧内纸团被 clean_alpha 分量过滤
  去掉，运行时 prop_ball 在 34×60ms=2.04s 锚点接管飞行）；
  94–105 抬爪目送+傲娇眨眼，cel ≥35
  `clean_alpha(largest_only=True)` 清帧内重复纸团，无双球。
  释放对位证据：cel 33 纸团尚在爪边（源帧 92），cel 34 爪已
  挥出且帧内无球（源帧 93），cel 35 起无球（接触表可查）。
- **已知瑕疵（源片取景，不可恢复）**：源视频中猫向右漂移，
  蹲伏蓄势段右耳被源画面右沿裁掉（cel 约 19–31，cel 19–21
  耳尖有灰残），目送段左耳尖贴源画面左沿（cel 35 起）；
  拼接已尽量压缩裁耳段时长，彻底修复只能重生成视频。
  表演本身可读：抱臂→瞥球→蓄势→拍球→flick 出手→目送。
- 自检：接触表 sheet_blackcat_trash_{dark,light}.jpg 已目检；
  双阈值（>100/>25）边缘检查 L/R/T/B 触边均为 **0**（最小边距
  L≥13 / R≥13 / T≥19 / B=8px，基线 8px）；loader 模拟复核
  5 角色共 **35 包**帧数/序号 0..n−1 全部一致，blackcat 7/7。
  **黑猫齐 7 包，按顺序约定下一角色为哲学家（本轮未开）。**

### 待办

- Windows build.bat 编译 + 实机：角色切换菜单出现「猫」、设置页
  角色卡封面、拎后颈皮拖拽、fall 落地恢复、wait 洗脸循环、摸摸
  台词气泡、trash 拖文件删文件纸团 2.04s 出手对位（并实机确认
  trash 裁耳瑕疵是否可接受，不可接受则重生成该条视频）。

## 2/3 希腊哲学家「老哲」(philosopher) — 7/7 包齐（2026-12-10）

参考图左中哲学家（卷曲灰白胡须、月桂冠、奶油长袍+蓝斜披、持卷轴
与木笔、棕凉鞋），裁图 `style_pilot/philosopher_ref_crop.png`，定妆图
`style_pilot/philosopher_pilot.png`（bright 3D vinyl-toy）。角色 id
`philosopher`，显示名「老哲」，右键 glyph「哲」，扫目录自动发现。
**本轮视频额度上限 6 条，用满 6 条做满 7 包**：enter/pet/hold/fall/
wait/trash 各 1 条，**idle 取 pet 片尾** 115–144 捋须收势段（黑猫
idle 借 pet 片尾先例），未单独生成 idle 视频。全部未提交，未经
Windows build.bat 编译/实机验证。机甲/水晶团本轮未做。

### 资产（紧凑画布，BATCH7/8/9 规范）

生产脚本 `~/petv3_work/philosopher_build.py`，记录
`~/petv3_work/segments_philosopher.json`。统一 scale **S=0.3275**
（idle 源中位高 1114.5px → 365px 锚定），并集 bbox + 5% 边距、
基线 8px。源视频 704×1232 竖版 15fps 抽帧，各片人物高一致
（≈1115px），无一包需重归一化。

| pose | 帧数 | 源段（15fps） | 画布 | 人物中位高 | 播放 |
|---|---|---|---|---|---|
| idle | 30 | pet 片 115–144 捋胡须点头收势 | 190×392 | 365.0 | 66ms ping-pong ≈3.9s |
| enter | 26 | enter 片 28–53 迈步到中央→举木笔致意 | 239×394 | 366.5 | 48ms ≈1.25s |
| pet | 48 | pet 片 5–28 + 62–85 胡须摸乱大笑→扶正月桂冠 | 247×412 | 366.8 | 52ms ≈2.50s |
| hold | 36 | hold 片 45–80 拎披风领口悬空、抱紧卷轴 | 240×422 | 373.5† | 66ms ping-pong |
| fall | 66 | fall 片 9–14 + 26–49 + 70–105 拼接 | 255×432 | 255.1‡ | 52ms ≈3.43s |
| wait | 33 | wait 片 80–112 展开卷轴研读→木笔点字→捋须 | 192×388 | 358.9 | 66ms ping-pong |
| trash | 47 | trash 片拼接（见下）写两笔→揉团抛投 | 255×390 | 355.3 | 60ms ≈2.82s |

† hold 含顶部手指，不与站立比。‡ fall 含坐姿段，不与站立比。
另装 base 图 philosopher_idle/hold/fall/trash.png（各包首帧，
设置页封面用 idle base）。

选段说明：
- **pet 拼接**：5–28 胡须渐乱、月桂冠滑到肩头大笑 → 跳过 29–61
  持续大笑 → 62–85 抬手扶正月桂冠、胡须仍蓬乱。拼接点 cel 23→24
  两边手臂均上举，跳切可读。
- **fall 拼接**：9–14 腾空跌落（cel 0–1 只有下半身入画，源画面
  顶部裁切，52ms 一闪的掉入感）→ 26–49 跌坐、卷轴被抛起上升 →
  跳过 50–69 卷轴冲出源画面顶部段 → 70–105 卷轴回落接住、抱紧、
  撑地起身。cel 32 卷轴在画面上方只剩一小片（源帧 70），可读。
- **trash 拼接与锚点**：14–39 低头在纸上写两笔（cel 0–25）→
  70/76/82/88/94/100/102 揉团（stride，cel 26–32）→ 103–116
  挥臂抛投→目送摊手捋须；**释放 cel 38 = 源帧 108**（纸团刚离
  手指，帧内尚见纸团贴手），38×60ms=**2.28s** 与 pet_window.cpp
  锚点一致；cel ≥39 `clean_alpha(largest_only=True)` 清帧内纸团，
  运行时 prop_ball 接管飞行，无双球。cel 44–46 右侧有一小片深色
  残留（木笔/纸团碎片），接触表可见、实机尺寸下不明显。
- **hold 手指**：拎领口的手指保留为梗，u2net alpha 全程稳定
  （接触表 36 cel 手指无闪烁，未需黑猫式粉色掩码修复）；手指从
  画面顶部入画、顶部平切为设计口径。

### 代码接入（pet_window.cpp / pet_lines.cpp / settings.html）

1. `FrameIntervalMs()`：新增 `ph` 并入 v3 家族——wait 66 / hold 66 /
   trash 60 / pet 52 / idle 66ms（enter 全角色 48ms、fall 在
   AdvanceFrames 52ms 不变）。
2. `AdvanceFrames()` fall 的 v3 一镜到底门控加 philosopher。
3. `PoseSkipsMotion()`：philosopher 与 hoodie 同口径（wait/hold/
   fall/dizzy/trash 不叠加运行时 bob/sway）。
4. 右键面板 `char_glyph`：philosopher → 「哲」。
5. trash 锚点：`trash_launch_s_` 链加 philosopher 分支 **2.28f**
   （cel 38 × 60ms）；`StampOverlayProps` 纸团分支改为
   voyage || jiaojiao || blackcat || philosopher（同轨迹参数）。
6. `pet_lines.cpp`：新增 `PhilosopherLine`（pet/wake/wait/hold/
   fall/trash 各 2–3 句掉书袋台词）+ 分发。
7. `settings.html` PET_META 加 philosopher（name「老哲」+ blurb，
   最小增量，未动晚间大批改动）。
8. `build_frames.py` JOBS 加 7 条 philosopher 记录行（仅记录、
   防回归，附"勿走 process/pick_window 重跑"警告）。
粒子沿用默认爱心，未另做。

### 自检（本轮已跑）

- Loader 模拟：6 角色共 **42 包**帧数/序号 0..n−1 全部一致
  （既有 35 包未动）；philosopher 7/7 齐。
- 边缘检查（philosopher 7 包）：双阈值（>100/>25）L/R/T/B 触边
  均为 **0**；最小边距 L≥8 / R≥9 / T≥18 / B≥7px。
- 常数因子：char_scale_factor = 220 ÷ 392 = **0.5612**（与既有
  角色 0.54–0.56 同量级）。
- 接触表：sheet_philosopher_{idle,enter,pet,hold,fall,wait,
  trash}_{dark,light}.jpg 已逐包目检（dark 全 7 包、light 抽查
  fall/trash；抠图干净、表演可读、trash cel 38 出手/cel 39 起
  无球、hold 手指稳定）。
- 括号配平：pet_lines.cpp 三类括号全平衡；pet_window.cpp 括号
  计数差与 BATCH9 黑猫轮记录一致（`(` 比 `)` 少 1、`[` 比 `]`
  多 1，来自晚间大批未提交改动），本轮增量自身平衡。
- git diff 通读：本轮增量仅限上述代码文件 + 本记录 + JOBS 记录行
  + philosopher 资产/接触表/定妆图/裁图（源视频被 .gitignore
  排除，仅本地保留）；晚间批次与黑猫改动全部保留未还原。
  **未提交 git，未做 Windows 编译/实机验证。**

### 待办

- Windows build.bat 编译 + 实机：角色切换菜单出现「哲」、设置页
  角色卡封面、拎领口拖拽、fall 跌坐接卷轴恢复、wait 研读循环、
  摸摸台词气泡、trash 拖文件删文件纸团 2.28s 出手对位。
- 下一角色按顺序为机甲（本轮未开；水晶团已排除）。

## 3/3 绿色机甲「大铁」(mech) — 7/7 包齐（2026-12-10）

参考图居中靠后绿色机甲（绿色做旧装甲、单颗青色发光眼、黑机械
臂腿、体型魁梧），裁图 `style_pilot/mech_ref_crop.png`，定妆图
`style_pilot/mech_pilot.png`（bright 3D vinyl-toy、高光泽、全身
基线）。角色 id `mech`，显示名「大铁」，右键 glyph「机」，扫目录
自动发现。**本轮视频额度上限 6 条，用满 6 条做满 7 包**：
enter/pet/hold/fall/wait/trash 各 1 条，**idle 取 enter 片尾**
82–111 站立眼灯呼吸段（见下，未单独生成 idle 视频）。水晶团未
生产。全部未提交，未经 Windows build.bat 编译/实机验证。

### 资产（紧凑画布，BATCH7/8/9 规范）

生产脚本 `~/petv3_work/mech_build.py`（+ `mech_fix.py` 两处后修），
记录 `~/petv3_work/segments_mech.json`。源视频 768×1056 竖版
15fps 抽帧，各片取景差约 5%，故**逐包 scale = 365 ÷ 该源片站立
参考高**（黑猫 enter 重缩放先例的推广，站立高锚定一致）：idle
0.3780 / enter 0.3742 / pet 0.3610 / hold 0.3596 / fall 0.3643 /
wait 0.3628 / trash 0.3585。并集 bbox + 5% 边距、基线 8px。
**混合抠图**：`max(u2net, 饱和度/暗度色键)` 后 `clean_alpha`——
u2net 单独会丢细黑机械臂腿（pet 片尾帧只剩躯干），色键单独会丢
白色纸团；混合后腿臂完整、纸团保留、蒸汽保留灰边、地面影基本
去除（切图对比 `~/petv3_work/mech_cuttest3.jpg`）。

| pose | 帧数 | 源段（15fps） | 画布 | 人物中位高 | 播放 |
|---|---|---|---|---|---|
| idle | 30 | enter 片 82–111 眼灯呼吸+蒸汽丝 | 296×392 | 365.6 | 66ms ping-pong ≈3.9s |
| enter | 26 | enter 片 20–45 重步踏入→眼灯亮起 | 316×399 | 364.1 | 48ms ≈1.25s |
| pet | 48 | pet 片 30–77 弯月眼开心小震+喷蒸汽 | 306×394 | 351.8 | 52ms ≈2.50s |
| hold | 36 | hold 片 64–99 拎圆脑袋悬空蹬腿 | 305×393 | 357.8† | 66ms ping-pong |
| fall | 66 | fall 片 21–39 + 60–75 + 88–118 拼接 | 308×406 | 228.6‡ | 52ms ≈3.43s |
| wait | 33 | wait 片 70–102 眼灯扫描→肩阀泄压 | 270×393 | 365.7 | 66ms ping-pong |
| trash | 47 | trash 片拼接（见下）捏扁纸团抛投 | 304×391 | 359.6 | 60ms ≈2.82s |

† hold 含顶部手指，不与站立比。‡ fall 含坐姿段，不与站立比。
另装 base 图 mech_idle/hold/fall/trash.png（各包首帧，设置页
封面用 idle base）。

选段说明：
- **idle 借 enter 片尾**：pet 片尾 120–149 虽是圆眼呼吸收势，但
  源画面右肩与脚底被画面边缘裁掉（全段如此，不可恢复）；改用
  enter 片 82–111 站立段（边距完整、青眼光晕明暗呼吸、偶有
  蒸汽丝、机身微沉浮），与 enter 同造型衔接最顺。
- **fall 拼接**：21–39 腾空掉入（cel 0–1 头部贴源画面上沿，
  52ms 一闪的掉入感）→重砸坐地尘土飞扬、眼灯变红眩晕；
  60–75 坐着缓神；88–118 手撑地撑起→站直、眼灯恢复青色。
  砸地尘土保留在帧内作冲击效果（混合抠图已削薄）。
- **trash 拼接与锚点**：8–29 举起纸团看它（cel 0–21）→
  38/48/58/68/78 双手捏扁（stride，cel 22–26）→ 83–102 挥臂
  抛投→目送收手；**释放 cel 32 = 源帧 88**（纸团刚离爪飞向
  左侧），32×60ms=**1.92s** 与 pet_window.cpp 锚点一致；
  cel ≥33 `clean_alpha(largest_only=True)` 清帧内纸团，运行时
  prop_ball 接管飞行。cel 36 原有与手臂连通的白色纸团运动
  模糊（双球风险），`mech_fix.py` 按白度区域清除；enter cel 12
  腿间白色背景残块同脚本清除。
- **hold 手指**：拎圆脑袋的手指保留为梗，混合抠图下 36 cel
  手指全程稳定无闪烁；手指从画面顶部入画、顶部平切为设计口径。
- **已知瑕疵（源片取景/造型漂移，不可恢复）**：pet/trash 源片
  机甲过宽，右肩在部分 cel 贴源画面右沿平切、脚底贴下沿；
  hold 个别 cel 手臂贴边；enter/fall 为装甲腿造型、pet/hold/
  wait/trash 为细黑机械腿造型（生成漂移，包间切换可见）；
  fall 眩晕眼为红色（非青眼转圈，表演可读）；wait 蒸汽泄压
  集中在段尾 cel 24–32，ping-pong 回放时蒸汽倒吸。彻底修复
  只能重生成对应视频。

### 代码接入（pet_window.cpp / pet_lines.cpp / settings.html）

1. `FrameIntervalMs()`：新增 `mc` 并入 v3 家族——wait 66 / hold 66 /
   trash 60 / pet 52 / idle 66ms（enter 全角色 48ms、fall 在
   AdvanceFrames 52ms 不变）。
2. `AdvanceFrames()` fall 的 v3 一镜到底门控加 mech。
3. `PoseSkipsMotion()`：mech 与 hoodie 同口径（wait/hold/fall/
   dizzy/trash 不叠加运行时 bob/sway）。
4. 右键面板 `char_glyph`：mech → 「机」。
5. trash 锚点：`trash_launch_s_` 链加 mech 分支 **1.92f**
   （cel 32 × 60ms）；`StampOverlayProps` 纸团分支改为
   voyage || jiaojiao || blackcat || philosopher || mech
   （同轨迹参数）。
6. `pet_lines.cpp`：新增 `MechLine`（pet/wake/wait/hold/fall/
   trash 各 2–3 句机械腔带“哔”台词）+ 分发。
7. `settings.html` PET_META 加 mech（name「大铁」+ blurb，
   最小增量，未动晚间大批改动）。
8. `build_frames.py` JOBS 加 7 条 mech 记录行（仅记录、防回归，
   附"勿走 process/pick_window 重跑"警告）。
粒子沿用默认爱心，未另做。

### 自检（本轮已跑）

- Loader 模拟：7 角色共 **49 包**帧数/序号 0..n−1 全部一致
  （既有 42 包未动）；mech 7/7 齐。
- 边缘检查（mech 7 包）：双阈值（>100/>25）L/R/T/B 触边均为
  **0**；最小边距 L≥11 / R≥12 / T≥17 / B≥7px。
- 常数因子：char_scale_factor = 220 ÷ 392 = **0.5612**（与既有
  角色 0.54–0.56 同量级）。
- 接触表：sheet_mech_{idle,enter,pet,hold,fall,wait,trash}_
  {dark,light}.jpg 已逐包目检（dark 全 7 包、light 抽查
  fall/wait/trash；抠图干净、细腿完整、表演可读、trash cel 32
  出手/cel 33 起无球、hold 手指稳定、wait 段尾蒸汽泄压）。
- 括号配平：pet_lines.cpp 三类括号全平衡；pet_window.cpp 括号
  计数差与 BATCH9 前两轮记录一致（`(` 比 `)` 少 1、`[` 比 `]`
  多 1，来自晚间大批未提交改动），本轮增量自身平衡。
- git diff 通读：本轮增量仅限上述代码文件 + 本记录 + JOBS 记录行
  + mech 资产（286 cel + 4 base）/接触表/定妆图/裁图（源视频
  被 .gitignore 排除，仅本地保留）；晚间批次、黑猫、哲学家
  改动全部保留未还原。**未提交 git，未做 Windows 编译/实机验证。**

### 待办

- Windows build.bat 编译 + 实机：角色切换菜单出现「机」、设置页
  角色卡封面、拎脑袋拖拽蹬腿、fall 砸地撑起恢复、wait 扫描
  泄压循环、摸摸弯月眼台词气泡、trash 拖文件删文件纸团 1.92s
  出手对位（并实机确认 pet/trash 右肩平切与装甲腿/细腿造型
  漂移是否可接受，不可接受则重生成对应视频）。
- BATCH9 三角色（黑猫/哲学家/机甲）至此全部 7/7 齐；水晶团
  已排除不生产。

### 后修（2026-12-11）：wait 左肩甲溶解消失

- 用户实机反馈蒸汽出现后左手消失。逐帧核查：手/前臂全程在，
  真缺陷是 cel 14–23 左肩甲在源片中逐渐卷曲溶解（左臂区
  alpha 像素 5421→3815），手臂与躯干脱节；cel 24–27 蒸汽云
  团整块吞掉肩部，cel 28 起肩甲才在蒸汽下重新透出。
- 修复不耗视频额度：cel 13 完整肩甲同坐标嫁接 cel 14–27
  （躯干该段静止，模板匹配位移 0），羽化边缘；原帧蒸汽按
  白度提取后重新叠回嫁接层之上，肩甲透过蒸汽可见，与
  cel 28–32 自然衔接。接触表 sheet_mech_wait_{dark,light}
  已重出并目检；loader 模拟 49 包一致，双阈值（>100/>25）
  最小边距 L≥11/R12/T≥18/B8 零触边。未提交，未做 Windows
  实机验证。

## 后记（2026-12-11）：改名「青甲」+ 资产镜像朝左

用户反馈机器人朝向右边、其余角色朝左/正面，要求统一朝左且改名不用「大铁」。
新显示名「青甲」（英文 Qingjia），内部 id `mech` 不变。mech 全部 290 个 PNG
（7 包帧 + 4 张 base 图）逐帧水平镜像，头部/躯干改朝左；无文字印花，镜像无
反字问题。trash prop 参数同步翻转：start_x 0.14→0.86、dx −0.38→+0.38
（出手手改右侧、向右抛，与其余角色同口径）。接触表 sheet_mech_* 已重出。
其余六只审计结论：正面或朝左（hoodie wait 趴姿头朝左、xianjian sleep 面朝左），
且 hoodie 印花/老哲卷轴/剑仙酒葫芦带文字，未镜像。
