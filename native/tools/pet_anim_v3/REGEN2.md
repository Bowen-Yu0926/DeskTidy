# REGEN2 宠物重生成装配记录（2026-12-21）

额度：首轮 5 段 + 贝贝瘦身 5 段 + 布里茨 wait 1 段 = 11 段。
装配：fixed2/work/build_regen.py（24fps 抽帧、u2net 抠图、单全局仿射锚站立高、
画布/帧数与现行包一致），stage 接触表验收后 install。
接触表：~/workspace/desktidy_audit_2026-12-21/fixed2/regen_sheets/stage_*.jpg（+feet_*.jpg）
旧包备份：~/workspace/desktidy_audit_2026-12-21/fixed2/backup/
新片源在 videos/（media-generation-*-regen2-*.mp4），旧片源禁止重装对应包。

## 切点（24fps 源帧 start/stride/count，target 站立高 px）
- mech enter 26：13/4.36，target366。粗腿青眼、无影条、尾侧面站姿。
- mech wait 33：24/2.0，target366，ref36，mech-key。粗装甲腿、青眼、
  侧面蒸汽泄压循环（cel0/12-16/30-32 喷汽）；mech-key 带入地面影椭圆，
  已按低饱和中灰+底部区域清除，gapB=8、绿色机体高 356 与 idle 一致。
  旧 wait（细腿背面）备份 fixed2/backup/mech_wait/，机体跳变消除；
  enter 尾侧面与 wait 三分之四侧面朝向仍有差，靠接缝溶解缓解。
- mech fall 66：144/1.446，target325（源片腾空横展超画布 308 宽，降锚保完整；
  站立高 325 vs idle 365，fall 段约 -11%）。白底残块已按近白低饱和清除。
  腾空极值帧手/脚贴边。
- voyage fall 96：29/2.2，target355 cx+6。草帽全程不脱、双鞋完整、尾比 V。
  帽檐个别帧贴左缘。
- jiaojiao enter 26：64/3.2，target367。香蕉开场在地、抱起蹭、尾=wait 抱蕉。
- blackcat enter 26：56/5.56，target365。抱臂→坐下→爪到耳边，尾完整、粉耳。

## 贝贝瘦身全包（瘦脸瘦身、无袋鼠兜，眼镜全程在）
- idle 30：3/1.21 target389 cx+6；封面 hoodie_idle.png = idle_0 同步。
- pet 48：141/1.49 target360 cx+4 largest（去帧内心形，运行时粒子另有）。
- enter 26：22/2.76 target380 cx-20。站立掏手机→趴下，无溶解。
- wait 33：96/1.69 target380 cx-20。趴着打游戏，脚翘起。
  注：手机屏幕朝向偏观众（旧口径屏幕朝内只露背面），源片如此。
- fall 66：45/2.91 target360 cx+14。腾空翻滚、螺旋眼、扶眼镜、站起。
- hold 36：93/1.37 target349 gap31 cx+28。拎帽荡、抱臂。
- trash 47：分段映射 cel0-37 源 13→119、cel38=源123 释放、cel46=源189；
  target375，cx 分段 38:+4/39:+55/44:-35（掷出人物左移补偿）；
  cel38 起 largest-only 去帧内纸飞机，运行时 prop 纸飞机 cel38（2.28s）
  从 (0.82,0.34) 出生，无双飞机。尾敬礼。

## 未验证
Windows 实机：各包衔接（enter↔wait、fall→idle、trash prop 出生点）、
mech fall 缩放观感、贝贝 wait 尺寸与 Dock 空间。build.bat 未跑（Linux）。
