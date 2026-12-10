# BATCH7 — 全面排查（审计）确认问题修复（2026-12-10）

用户授权“执行”后对全面排查报告的全部属实问题直接修复。本批动了素材、
pet_anim_v3 工具/记录，以及 pet_window.cpp/.h 的蝴蝶轨迹一处（其余 C++
区域未碰）。未提交。修复脚本：`fix_batch7.py`（前任务）+ 本收尾记录。
被改 PNG 的备份在 `~/petv3_work/batch7/backup/`。
**全部改动未经 Windows build.bat 实机验证**（蝴蝶 C++ 改动尤其需要实机
确认轨迹观感）。

## 1. 剑仙旧 wait 包漏网 — 已删除

删除 `xianjian_wait_0..7.png`（旧画风、265×376 旧画布）。它此前会被
loader 装成正式 pose 并出现在右键菜单姿势胶囊里，点选后绕过“剑仙休息
一律转 sleep”的重定向直接播旧素材。删后 loader 模拟自检确认剑仙 pose
列表无 wait（见文末自检）。

## 2. 女孩 wait 近乎静止 — 已重建（24 帧）

- 诊断：旧包 40 帧里 cel 5–31 有 26 步近重复（举手雕像约 3.4s/循环），
  是选段本身动作量太小，不是假帧。
- 修复（`fix_batch7.py vw_fit/vw_install`）：从原视频换动作量大的选段
  重抽——源帧 46–69（放下手 → 张望 → 伸手抓），24 帧，紧凑画布
  259×407，S=0.3893 不变、基线 8px 不变，并集 [70,175,672,1151]，
  人物中位高 379.2。
- 复验：近重复步数 26/39 → **4/23**；循环折返平滑；画布/边距达标。

## 3. 蝴蝶与手脱节 — 已改帧驱动（C++，pet_window.cpp/.h）

- 诊断：蝴蝶是自由 Lissajous 轨迹，“躲闪”脉冲由全局时钟
  `anim_time_s_ mod 5.15s` 驱动，与帧号无关，经常在她手够不到的另一侧。
- 标定（新 wait 包）：伸手抓帧段 = cel 19–23，手悬停点 ≈ 画布
  (0.11W, 0.29H)；wait 状态下 facing_ 恒为 1，无需镜像修正。
- 改法：新增 `bfly_reach_`（取代 `bfly_dodge_`）。Tick 里由
  `frame_pos_`（wait 的真 ping-pong 浮点位置）算 reach：
  `smoothstep((frame_pos_ − 13)/6)`——cel 13→19 爬升、19–23 保持 1，
  ping-pong 倒放时对称回落，同步是结构性的。StampOverlayProps 里蝴蝶
  位置 = Lissajous 轨道点向手心点的 reach 混合；相位回归恒速
  `dt × 1.1`（去掉旧 dodge 加速项）；入场/退场包络 `bfly_env_` 未动。
- 复验：括号配平（cpp {1044/1044}、(3529/3529)、[212/212]；h 全配平）；
  git diff 通读确认只动 SetCharacter 复位、Tick 蝴蝶块、StampOverlayProps
  蝴蝶块和 .h 成员四处，未碰气泡/菜单/时长区域；全仓无 `bfly_dodge_`
  代码残留（仅新注释里提及旧机制）。
- 视觉证明：`proof_voyage_butterfly_reach.jpg`——按新公式把蝴蝶合成到
  cel 13/16/19/20/21/22/23：cel 19–23 蝴蝶精确落在她举起的指尖上，
  cel 16 在半途（reach 0.5），cel 13 还在轨道上（reach 0）。

## 4. 剑仙 enter 坐姿帧底部黑残块 — 已清（sleep 小黑点顺带）

坐姿段 cel ~20–29 袍摆底部与轮廓连通的黑色环境碎片（BATCH6 的独立
小岛规则够不着），按“底部带 + 近黑 + 葫芦 S≈0.52 门槛保护”做区域
清理；sleep cel 20 袍摆下小黑点一并清掉。深/浅底拼图复验：残块消失，
袍摆/葫芦/靴子轮廓无缺口。

**保留未清（重申）**：① sleep 抬头帧下颌后的树皮条——被头发/面部四面
包围，强清会在发内留透明豁口；② sleep 袍摆左下与轮廓相连的树根/地面
块——清掉会切坏袍摆落点。两者根治只能重生成该段视频（见 BATCH6.md 3c、
XIANJIAN_FIX.md）。

## 5. 女孩 trash cel 39 帽檐彩虹污渍 — 已修

单帧问题，用相邻帧同区回填，实际回填 2809 px；拼图复验污渍消失、
帽檐纹理连续。

## 6. 女孩 trash cel 41 纸团影 — 已收尾（本轮重做）

- 背景：cel 41 是运行时纸团的出手帧，帧内还烘焙着一团离手的纸团
  运动拖影（蓝灰核 + 近白拖尾，横在她右眼/脸颊前并甩向画布右侧）。
- 前任务的 fix9 版（整块 x216–272,y118–175 用 cel 40 羽化融合）经目视
  复验**不合格**：区域位置偏高偏左，团影的左下核与右侧拖尾都残留
  （深/浅底均可见半透明灰蓝污渍）。
- 本轮重做（从 backup 原帧出发）：① 色彩门控检测蓝灰核+光晕
  （B−R>16 & B>100 等，815 px，bbox x194–237,y141–175），以 cel 40
  同区预乘 alpha 羽化融合替换；② 近白拖尾（低饱和 S<62、V>115）
  同法清理 254 px；③ 帽檐上被拖尾染上帽色的一段（x222–288,
  y130–200）整区用 cel 40 羽化替换，恢复编织纹理。
- 复验：相对原帧显著变更 2419 px，全部落在 x189–262,y118–205 的团影
  范围内；蓝灰核检测残留 **0 px**；深/浅底目视：团影消失、发梢边缘
  自然、无糊块，脸部/帽檐干净。画布 288×403 不变。

## 7. 道具交接双影（男孩 trash）— 核查后无需清理

男孩 trash cel 36–37 手里的烘焙纸飞机经逐帧核查与运行时道具出手点
重合，属于同一位置的交接，不构成双影，未动素材（女孩侧的烘焙残留
即第 6 项，已清）。

## 8. 男孩 wait 开头小冻感 — 已修剪（31 帧）

新版选段开头约 5 帧近静止。`fix_batch7.py hw_trim` 删掉已装包的
cel 0–4 并重编号，循环起点落在微笑 build-up 处：36 → **31 帧**，
近重复 **0/30**，折返平滑。等效源起始帧 60 → 65（hoodie_wait_v2）。

## 9. 废弃素材清理 — 已删 74 个文件（4.39 MiB）

删除确认永不加载的残留：hoodie_sleep ×4、voyage_sleep ×4、
voyage_walk ×6、voyage_stand ×4、xianjian_walk ×8、base-only 旧图
（hoodie_stand/hoodie_walk/xianjian_stand/pixehood_stand/pixehood_walk）
及 pixehood 全部文件。删前逐个用 loader 的 pose/角色列表逻辑复核
不可达，删后自检三角色 21 个 v3 pose 完整无缺（见文末）。

## 记录同步（防回归）

- `build_frames.py` JOBS 的 voyage_fall 改为 BATCH6 实际参数
  （起始帧 10、丢帧 [11,12,13,19,20,21]、扩展段原片 70–111、96 帧、
  画布 288×486），并加注释指向 fix_batch6.py——消除“重跑 JOBS 把
  fall 打回丢帽 60 帧版”的陷阱。
- `refit_compact.py`：PINNED 中 voyage_fall (10,60) → (10,96) 并注
  明只是计数护栏、勿按普通切片 refit；hoodie_wait_v2 (60,36) →
  (65,31)；voyage_wait 由 RECOVER 迁入 PINNED (46,24)，RECOVER 里
  删除旧条目。
- `~/petv3_work/segments_compact.json`：voyage_wait 更新为 24 帧 /
  259×407 / 并集 [70,175,672,1151] / 中位高 379.2；hoodie_wait_v2
  帧数 36 → 31。
- `~/petv3_work/segments_recovered.json`：voyage_wait 更新为
  start 46 / 24 帧（旧 start 14 / 40 帧记录已取代）。
- `BATCH5.md`：voyage_fall 人物中位高 218 更正为 **262.8** 并注明
  （218 是 BATCH6 重建前 60 帧旧版数据）。

## Loader 模拟自检（收尾重跑）

按运行时 pose 列表逐项核对 assets：3 个角色、**21 个 v3 pose 全部
完整、帧号 0..n−1 无缺号**；剑仙无 wait；凡有记录的 pose 帧数与
segments_compact.json（剑仙 sleep/enter/trash 与
segments_xianjian_fix.json：58/30/43）**全部一致**。
