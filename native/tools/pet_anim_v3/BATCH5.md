# BATCH5 — 紧凑画布统一 + 裁切修复（2026-12-10）

## 病根与修法

旧 `build_frames.process()` 用**中位 bbox** 做单一仿射拟合（scale=min(cw·0.97/bw, ch·0.97/bh)，off_y=(ch−3)−med[3]·scale）：动作摊得开的离群帧超出画布被硬裁（用户截图实证：hoodie fall 右手和眼镜被切）。同时每个 pose 各自撑满自己的画布，画布规格参差（idle 314×376、wait 540×376、trash 960×752），人物相对大小忽大忽小（如 hoodie_trash 旧 scale 0.732，人物高 731px，其它 pose 约 0.36/365px），大画布的透明空白还白白挡桌面点击。

新拟合 `build_frames.process_union()`（旧 `process()` 原样保留、可切换；本轮由 `refit_compact.py` 驱动，cuts 缓存在 `~/petv3_work/refit_cuts/`）：

- 画布 = 该段**全帧并集 bbox**（alpha>100）× S + 边距（左右/顶 ≈5%，min 6px）
- **同角色统一缩放 S**：以该角色 idle 人物实际像素高度为锚——S = 现装 idle 人物高 365px / idle 源视频中位人物高。hoodie S=0.3672（源 994）、voyage S=0.3893（源 938）、xianjian S=0.3440（源 1061）。其它 pose 按源视频相对大小等比，不再各自撑满
- **脚底基线统一**：并集底边距画布底边恒为 BASE_PX=8px，所有 pose 一致，切换 pose 落点不跳
- 视频、选段、帧数、播放方式全部不变，只改拟合与画布

## 诊断（修复前，alpha bbox 碰边统计）

任意边碰边（含底边基线）帧数：hoodie_fall 60/66、voyage_fall 57/60、xianjian_fall 29/56——其中底边是脚底基线贴边（设计，非病）。按 alpha>100 逐边拆解后的真裁切判定：

| pose | 真裁切证据（thr>100） | 判定 |
|---|---|---|
| hoodie_fall | 顶碰 11 帧，minL=1 / minR=8；接触表实证翻滚段（约 cel 5–13）身体被 cel 边缘切掉 | **真裁切** |
| voyage_fall | 顶碰 28 帧，minR=4 | **真裁切** |
| hoodie_enter | 顶碰 8 帧（平台值） | **真裁切** |
| voyage_hold | 顶碰 1 帧，minR=2 | 轻微贴边 |
| voyage_trash | 顶碰 2 帧 | 轻微贴边 |
| xianjian_fall | L/R/T 碰边 0（最小边距 L88/R89/T5） | 未裁，顶边贴近 |
| xianjian_hold | L/R/T 碰边 0（顶最小边距 4） | 未裁 |
| idle / pet 各 pose | 碰边以底边基线为主；pet 顶边是外部手从上方入画摸头（设计）；xianjian_idle 顶碰 4（发梢） | 非裁切，但按统一规格一并重装 |

（xianjian_enter 诊断为真裁切最重——左 9 / 右 11（平台）/ 顶 14；xianjian_trash 无 L/R/T 碰边——这两个 pose 连同 xianjian_sleep 已移交单独任务收尾，见文末。）

注：hoodie_fall 个别坐姿帧（如 cel 35）的眼镜在**源视频里本身就贴右边缘**，属源头裁切，重装只能保证不再二次裁切，无法恢复源片没有的内容。

## 修复结果（18 个 pose 已装入）

| pose | 画布 改前 → 改后 | S | 人物中位高（改后） |
|---|---|---|---|
| hoodie_idle | 314×376 → 222×394 | 0.3672 | 365 |
| hoodie_wait | 540×376 → 223×401 | 0.3672 | 367 |
| hoodie_enter | 540×376 → 236×399 | 0.3672 | 363 |
| hoodie_pet | 314×376 → 271×465 | 0.3672 | 399（含上方入画的手） |
| hoodie_hold | 444×360 → 224×463 | 0.3672 | 430（源片拎起伸展姿态） |
| hoodie_fall | 325×360 → 271×387 | 0.3672 | 270（翻滚/趴姿） |
| hoodie_trash | 960×752 → 271×400 | 0.3672 | 367 |
| voyage_idle | 295×376 → 288×394 | 0.3893 | 365 |
| voyage_wait | 430×360 → 258×407 | 0.3893 | 379 |
| voyage_enter | 430×360 → 269×405 | 0.3893 | 375 |
| voyage_pet | 430×360 → 288×479 | 0.3893 | 347 |
| voyage_hold | 257×360 → 280×413 | 0.3893 | 355 |
| voyage_fall | 378×360 → 288×486 | 0.3893 | 262.8（翻滚/趴姿；BATCH7 更正——原表 218 是 BATCH6 重建前 60 帧旧版数据，现版 96 帧以 segments_compact.json 为准） |
| voyage_trash | 430×347 → 288×403 | 0.3893 | 361 |
| xianjian_idle | 295×376 → 256×403 | 0.3440 | 365 |
| xianjian_pet | 329×376 → 256×419 | 0.3440 | 379 |
| xianjian_hold | 347×376 → 235×389 | 0.3440 | 351 |
| xianjian_fall | 377×376 → 244×445 | 0.3440 | 357 |

三人 idle 人物高精确锚定 365px；其余 pose 的人物高低差异（fall 趴姿更矮、hold 伸展更高、pet 含入画的手）是源视频本身的相对大小，同一 S 下如实保留——这正是「人物比例一致」的含义。完整机器记录：`~/petv3_work/segments_compact.json`。

hoodie_wait 特别说明：按 WAIT_REDO.md 记录的**新视频**（`media-generation-hoodie-wait-phone-v2-…`，start_frame=60、36 cel）重装，未用废弃的旧视频选段。

batch1 选段找回：idle/wait/sleep 的 segments 记录已被覆盖丢失，本轮用「装入帧 bbox 序列模式匹配 + 旧中位拟合精确复算校验」找回并验证：hoodie_idle start=56（校验误差 0.44px）、voyage_idle start=78（0.23px）、xianjian_idle start=24（0.42px）、voyage_wait start=14（0.15px）——均为亚像素级吻合，选段无误。记录在 `~/petv3_work/segments_recovered.json`。

## 复验（装入后，verify_compact.py）

- **18 个 pose 左/右/上碰边帧数全部为 0**（alpha>100）；最小边距 L/R ≥10px、T ≥18px、底边基线距 7–9px（设计值 8，±1 为取整差），全 pose 一致
- loader 点数核对：18 个 pose 帧数与装入数全部一致（30/36/26/48/36/66/47、30/40/24/48/36/60/42、30/48/36/56）
- base 回退图 `<pose>.png` 仅在原有 base 的 pose 上同步刷新为新画布（idle/hold/fall/trash）
- 接触表看图（sheet_*_dark/light.jpg，本目录）：hoodie_fall 翻滚段手/眼镜完整、不再被切；voyage_fall 帽子全程在框内；xianjian_fall 袍摆/葫芦/发丝完整；voyage_hold 宽檐帽不再贴右边；hoodie_trash 纸飞机投掷段完整；hoodie_wait 新版眼镜端正、手机亮屏。动作连贯、落点稳定
- 已知残留：voyage_fall cel 48 附近有一小块灰色源片残留物（源视频内容，非画布裁切，旧包同样存在）；源头本身裁切的个别帧（如 hoodie_fall cel 35 眼镜贴源片右缘）无法靠重装恢复

## 移交（不在本轮范围）

**xianjian_sleep、xianjian_enter、xianjian_trash 三个 pose 由另一个任务收尾**（用户新报：sleep/enter 有阴影、trash 切垃圾看不清、sleep 太短——该任务会做最终版，含紧凑画布拟合）。本轮**未重装这三个 pose**（assets 里仍是旧包，已核对文件未动），`refit_compact.py` 里以 EXCLUDE_JOBS 显式排除，`fix_sleep_recovery.py` 已标记废弃勿用。

## 工具

- `refit_compact.py` — 本轮驱动：bboxes（选段找回）→ cuts（抠图缓存）→ fit（并集紧凑拟合，输出 stage + segments_compact.json）
- `install_compact.py` — stage → assets 装入 + base 刷新 + loader 点数核对
- `verify_compact.py` — 装入后碰边/边距/人物高复验
- `diagnose_clipping.py` — 修复前逐 pose 碰边诊断
- `build_frames.py` — 新增 `process_union()`（并集紧凑拟合）；旧 `process()` 中位拟合原样保留可切换；segments.json 选段记录未动
- 环境注记：u2net 推理须用 2 线程 session（默认 4 线程在本机 1.5 CPU 上严重抖动，约 17s/帧 → 约 2.7s/帧）；venv 在 `~/petv3_work/venv/`（/tmp 下的旧 venv 已随重启丢失，勿再用 /tmp 路径）
