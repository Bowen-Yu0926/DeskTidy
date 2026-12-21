# 剑仙 enter/sleep 重生成 + fall 补靴 — 2026-12-21

用户确认路线（审计见 ~/workspace/desktidy_xianjian_audit/AUDIT.md）：
enter+sleep 重生成，fall 修图补靴。旧包备份在审计目录 backup_old/。
**未提交推送；未过 Windows 实机验证。**

## 新片源（唯一有效来源，禁止用旧 sleepin/wait-sleep 视频重装 enter/sleep）
- 视频：videos/media-generation-xianjian-sleep-tree-10s-0-24bfdd9c-9431-48ba-9e07-73ae5af68982.mp4
  （720×1280，10.0s，定妆图 refs/xianjian-3d-ref 参考生成，本轮只生成 1 段）
- 一段同时产 enter+sleep：站立→坐下靠树伸腿→闭眼睡稳，同树同姿势衔接。
- 抽帧 15fps；enter = 源帧 15..44（30 cel），sleep = 源帧 72..129（58 cel，66ms ping-pong）。
- 抠图 u2net + clean_alpha + 去污染；**树干会被 u2net 当背景抠掉**，故树层单独
  从源帧色度分割（棕干+绿叶）提取为静态层逐帧垫在人物后（固定机位，树不动）。
- 缩放 S=0.3373（站立人物高 1082px → 365px 锚）；紧凑画布 union bbox+5% 边距、
  底基线 8px：enter 267×405，sleep 250×405（旧 244×411 / 242×306）。
- 验收：双靴全帧完整、树干/树冠入画、无黑影残留、地面间隙 enter 7–19 / sleep 恒 8；
  接触表 ~/workspace/desktidy_xianjian_audit/fixed/sheet_{enter,sleep}_fixed.png。
- 已知小瑕疵：树干右缘/树冠顶为源画幅裁切（平边）；enter #4–6 袍摆有灰影；
  sleep 点头幅度小（呼吸微动为主）。

## fall 补靴（修图，未重生成）
- #36–55：袍摆下摆渐抬（36–45 渐进），从 idle 移植双靴（0.88 缩放）露在袍摆下，
  地面线与原包一致（底间隙 7–8）；#46–55 地面剑淡出，靠运行时溶解回 idle 的手剑。
- 验收表 fixed/sheet_fall_fixed.png。手剑 graft 因袖子遮挡放弃，未做。
