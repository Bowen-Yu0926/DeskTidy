# 第 4 批（收尾轮）+ 性能补强记录（2026-12-09）

9 段视频全部生成成功（无 429、无重试），抽帧/抠图沿用 build_frames.py
管线，新装帧脚本 install_batch4.py。运行时改动都在 pet_window.cpp/.h。

## 装入结果（全部通过接触表看图，loader 点数核对一致）

| pose | 源段 | cel | 画布 | 播放 |
|---|---|---|---|---|
| hoodie_hold（拎帽子垂着） | 2.93s 起 2.4s | 36 | 444×360 | 66ms ping-pong |
| voyage_hold（按帽荡秋千） | 2.0s 起 2.4s | 36 | 257×360 | 66ms ping-pong |
| xianjian_hold（抱臂踏剑） | 3.47s 起 2.4s | 36 | 347×376 | 66ms ping-pong |
| hoodie_fall（真摔扶眼镜） | 1.07s 起 4.4s | 66 | 325×360 | 66ms 一次性正放 |
| voyage_fall（翻跟头接帽） | 0.67s 起 4.0s | 60 | 378×360 | 66ms 一次性正放 |
| xianjian_fall（踏剑落地） | 1.33s 起 3.67s | 56 | 377×376 | 66ms 一次性正放 |
| hoodie_trash（折纸飞机） | 2.0s 起，stride 2 | 47 | 960×752 | 66ms 一次性正放 |
| voyage_trash（揉纸团抛投） | 0.67s 起，stride 2 | 42 | 430×347 | 66ms 一次性正放 |
| xianjian_trash（挥剑化光尘） | 1.07s 起，stride 2 | 43 | 396×376 | 66ms 一次性正放 |

- trash 源视频节奏慢（折纸/揉团约 5s），用 stride 2（7.5fps 源）压到
  约 3s 播完；build_frames 的 JOBS 新增 (stride, largest_only) 扩展位。
- largest_only（仅 hoodie/voyage trash）：扔出后画面里的飞机/纸团只保留
  最大连通域会被删掉——飞出去的道具由运行时独立小图画，帧里再有一份
  就是两个。成片核对：扔出后双手空空、无残留道具。
- xianjian_fall 第一版（1.07s 起）前几帧头被视频画面上沿切掉，已弃用，
  改 1.33s 起重跑；新版仅最前面 2–3 帧发梢轻微贴边（入画感），可用。

## 运行时适配（pet_window.cpp）
- FrameIntervalMs：hold/trash 对 v3 三人改 66ms（旧包仍 160/210ms）。
- AdvanceFrames：hold 密集包（≥12 cel）加入 ping-pong 分支；trash
  密集包关 crossfade（同 pet 的处理）。
- 道具发射时刻按成片逐个对齐（trash_launch_s_，drop 时按角色写入）：
  纸飞机 2.45s（折完哈气扔出在 cel≈38）、纸团 2.70s（cel≈40）、剑仙
  光尘 0.65s 起 1.2s（主挥剑段 cel 8–23）。状态时长同步加垫：密集包
  voyage +1500ms、其余 +600ms，保证道具飞完不被状态结束切掉；
  OverlayActive 的 trash 窗口改为 launch+1.5s。

## 性能补强：已解码 cel 缓存（本轮追加，用户核心要求“不能卡”）
问题：SetPose 原来每次切姿势都把该 pose 的全部 PNG 用 GDI+ 重新
解码+缩放（36–66 张），点摸摸/抓起这种延迟敏感入口会顿一下。

实现（pet_window.cpp/.h）：
- StorePoseCache / RestorePoseCache / EvictPoseCache /
  InvalidatePoseCache；缓存键 (character, pose)，存 frames_pargb_ +
  frames_alpha_ + 已生成的 frames_pargb_flip_ + 姿势 stride。
- 流转：切姿势时先把“离开的姿势”整包移进缓存（move，不拷贝），
  ClearFrames 后先查缓存——命中就直接恢复成员并走原 SetPose 尾巴
  （frame 复位/Rebase/Present 不变），未命中才走原解码循环。
  当前显示中的姿势永不驻留缓存（恢复时移出、切走时存回），内存不
  双计。播放/ping-pong/一次性/姿势过渡逻辑一行未动，只换帧来源。
- LRU：std::list（MRU 在前）+ unordered_map，总字节（pargb+alpha+
  flip 实数）上限 64MB；淘汰从 LRU 尾开始、非热姿势优先，热姿势
  （idle/wait/pet/enter/sleep）只在别无可淘汰且仍超限时才淘汰；
  hold/fall/trash 用完可被先淘汰。
- 失效对齐：SetCharacter 整表失效，并且先 ClearFrames 再 LoadPosePacks
  ——否则 SetPose 里的 StorePoseCache 会把旧角色的帧按新角色名存进
  缓存（自审发现并已修）；Destroy 时整表失效；ClearFrames 本身不碰
  缓存（SetPose 的存→清→恢复顺序依赖这一点）。
- 成本：命中时切姿势 = 几次 vector move + 原尾巴的 Present，
  解码成本 0（原为 36–66 次 GDI+ 解码+双三次缩放，量级几十到
  上百 ms）。常驻增量：单包约 8–14MB（30–48 cel × 约 260KB PARGB
  + alpha 约 1/4），64MB 预算大约装得下三人的热姿势组合
  （idle+wait+pet+enter 约 40–50MB）+ 一两个临时包；超出的按 LRU
  回落到重新解码，不会无界增长。

## 验证
- loader 规则点数：21 个 v3 pose 全部一致、序号无缺口、每 pose
  单一尺寸（见安装脚本输出与复核脚本）。
- 接触表逐张看图（sheet_*_{dark,light}.jpg 同目录）：造型一致、
  边缘干净、帧间不跳；弃用/重跑只有 xianjian_fall 第一版。
- pet_window.cpp/.h 括号/圆括号配平 0 差。
- **未做 Windows 编译验证**（Linux 无 Win SDK）。本轮动了
  SetPose/ClearFrames 相邻逻辑和缓存新代码，务必在 Windows 跑
  native/build.bat 并实机验：反复点宠物（pet↔idle 切换应无顿挫）、
  抓起/甩出、拖文件删除看道具发射时刻、切换角色看帧不错乱。

## 还剩什么
- Windows 实机编译 + 验收（同上）。
- 推 GitHub 等用户指令（SSH 已通，见 TOOLS.md）。
- 本轮无其它未完成项：5 个交互 × 3 角色的帧与运行时均已齐。
