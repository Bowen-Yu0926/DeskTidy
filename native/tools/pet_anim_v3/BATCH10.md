# BATCH10 — hoodie 男生按 B 中美化定妆图重制（7/7 包全 B 版，wait 趴着打游戏已补齐，见文末）

定妆图 `~/workspace/desktidy_pet_redesign/hoodie_beauty_b.png`（碎发、
大圆框眼镜金鼻梁、白卫衣绿地球印花 PEOPLE / Love Your Head、黑裤
白鞋；定妆图绿色抽绳为偏差，生产口径纠回**白色**）。本轮视频额度
6 条用满（enter/pet/hold/fall/wait/trash 各 1，640×1168 竖版），
idle 借 enter 片头，未单独生成。**未提交 git，未经 Windows
build.bat 编译/实机验证。** 只换 hoodie 资产帧与本记录，未碰代码
逻辑（build_frames.py JOBS 记录行本轮未更新，防回归时注意 hoodie
旧 JOBS 行已与新资产不一致）；工作区其他未提交改动全部保留。

## wait 变更（用户补充，2026-12-11）

现 wait 看手机动画手机屏幕镜像，用户改定 wait 为「趴着打游戏」，
先出效果图确认再生产。本轮已生成的站立看手机 wait 视频
（`videos/media-generation-hoodie-b-wait-0-*.mp4`）**搁置不安装**；
**wait 包仍为旧资产**（31 cel，旧造型），其余 6 包为新 B 版——
即当前是明确标注的 6 新 1 旧状态，等趴姿 wait 补齐。
趴姿效果图：`~/workspace/desktidy_pet_redesign/hoodie_wait_prone.png`
（趴姿横握手机、游戏画面正向可读非镜像、双脚翘起、抽绳白色）。

趴姿 wait 生产方案建议（待用户确认效果图后执行）：
- 帧数 33、66ms ping-pong 不变；横向宽画布（预估约 440–480×
  250–290），运行时 char_scale_factor=220÷idle 画布高 399≈0.551
  对所有 pose 同因子缩放，趴姿显示约 250×150px 量级，窗口随
  pose 画布变宽变矮，无需改代码即可承载（变形修复任务另行确认
  窗口锚点/底边对齐）。
- scale 锚定不用站立身高：趴姿透视缩短，按**头宽/眼镜宽与 idle
  对齐**定 scale（idle 头宽约 140px 画布量级），避免头忽大忽小；
  基线仍为并集底边 + 8px，肘/腹贴地，与站立共用地面线，切姿势
  时身体向下收、头顶降低，符合趴下直觉。
- 屏幕防镜像：wait 状态运行时 facing_=1 不镜像（pet_window.cpp
  等待/站立保持默认朝向），帧内屏幕正向即显示正向；生产时逐帧
  目检游戏画面数字可读。
- enter 衔接：现 enter 是站立掏手机，与趴姿 wait 不衔接；建议
  wait 轮同产一条「站立→趴下掏手机」enter 过渡（26 cel、48ms
  不变，倒放即起身），或接受 crossfade 硬切——待用户定。

## 资产（紧凑画布，BATCH7/8/9 规范）

生产脚本 `~/petv3_work/hoodie_b_build.py`，记录
`~/petv3_work/segments_hoodie_b.json`，旧资产清单
`~/petv3_work/hoodie_b_old_manifest.txt`（288 文件 md5，git 可
回滚）。统一 scale **S=0.3259**（idle 源中位高 1120px → 365px
锚定）；fall 源取景小约 9%，逐包 scale **S_fall=0.3547**（fall
站立尾段中位高 1029px → 365px，mech 逐包 scale 先例）。并集
bbox + 5% 边距（L/R 最小 12px、顶最小 20px）、基线 8px。
base 图 hoodie_idle/hold/fall/trash.png 已更新（各包首帧，
设置页封面用 idle base）。

| pose | 帧数 | 源段（15fps） | 画布 | 人物中位高 | 播放 |
|---|---|---|---|---|---|
| idle | 30 | enter 片 4–33 挥手→眨眼→手插兜 | 219×423 | 365.0 | 66ms ping-pong ≈3.9s |
| enter | 26 | 现行包见趴姿节（站立→蹲下+溶解） | 475×391 | 370.5 | 48ms ≈1.25s |
| pet | 48 | pet 片 10–33 + 66–89 害羞歪头眼镜下滑→推眼镜傻笑 | 233×415 | 351.1 | 52ms ≈2.50s |
| hold | 36 | hold 片 64–99 拎帽悬空蹬腿摇摆 | 209×425 | 349.4 | 66ms ping-pong |
| fall | 66 | fall 片 8–33 + 66–89 + 100–115 掉落→砸地→眩晕→撑起站直 | 252×446 | 259.8* | 变速（AdvanceFrames） |
| trash | 47 | trash 片拼接折纸飞机→瞄准吹气→抛出目送 | 233×420 | 352.0 | 60ms ≈2.82s |
| wait | 33 | 现行包见趴姿节（趴着打游戏） | 475×331 | — | 66ms ping-pong |

*fall 中位高含坐姿段，不与站立比。hold 含顶部手指。
画布列为补鞋修复后现值（2026-12-11 回填）；补鞋前 idle 219×399、
pet 233×393、hold 209×401、fall 252×421、trash 233×396、
enter 475×369、wait 475×312。

选段/修正说明：
- **idle 借 enter 片头**：pet 片尾（118–147）眼镜在源片约 f95
  后消失，弃用；改用 enter 片 4–33（挥手→眨眼→手插兜），与
  enter 包同源衔接最顺。代价：idle 前半带挥手、ping-pong 回放
  为反复招手，且源取景鞋被下沿裁（末帧鞋才入画、人物略缩）。
- **enter/idle 抽绳重染**：enter 源片抽绳为绿色（其余源片均
  白色），生产脚本逐帧检测两根抽绳列位置、窄带内绿色像素
  重染为白色（护印花：带宽 ±9px、高度限于胸口）；重染后抽绳
  白色、绳头留极小绿尖，地球印花有极窄竖痕，实机尺寸不明显。
- **pet 拼接**：10–33 歪头脸红眼镜下滑 → 跳过持续歪头段 →
  66–89 推眼镜傻笑；拼接点 cel 23→24 头部抬起，跳切可读；
  全程眼镜在脸、无真人手入画。
- **trash 锚点**：折纸段 stride 采样（源 15–100）+ 瞄准吹气
  （103–122）+ **释放 cel 37 = 源帧 124**（手已空、纸飞机刚
  离手），37×60ms=**2.22s** 与 pet_window.cpp 现有 hoodie
  trash_launch 锚点严丝合缝，未改代码；cel ≥38
  `clean_alpha(largest_only=True)` 清帧内纸飞机，运行时
  prop_plane 接管飞行，无双飞机。cel 36 纸飞机尚在手、cel 37
  手空、cel 38 起无飞机（接触表可查）。
- **hold 手指**：顶部指尖捏帽保留为梗，36 cel 手指稳定无闪烁；
  手指从画面顶部入画、顶部平切为设计口径。

## 已知瑕疵（源片取景/造型漂移，不可恢复，彻底修复需重生成）

- pet/trash/idle 源取景鞋被源画面下沿裁掉（裤脚贴基线），
  enter 段内人物略缩、鞋中途入画；hold/fall 鞋完整。
- 生成造型与定妆图有漂移：头身比小于定妆图（头约占身高
  45% vs 定妆图约 55%）、碎发更收敛；各包间一致，印花
  PEOPLE / Love Your Head 全程稳定可读，眼镜不闪烁。
- fall 前 2 cel 空中眼镜缺失、随后出现；fall 印花个别帧
  字形糊（小尺寸可读为绿印花）；fall 人物比例与其余包略异
  （腿更长），已用逐包 scale 对齐站立高。
- idle 挥手段 + 末帧缩身（见上）；enter 抽绳重染痕迹（见上）。

## 自检（本轮已跑）

- Loader 模拟：7 角色共 **49 包**帧数/序号 0..n−1 全部一致
  （含 hoodie wait 旧包 31 cel；jiaojiao trash 现 46 cel 为
  并行任务改动，非本轮）。
- 边缘检查（hoodie 新 6 包）：双阈值（>100/>25）L/R/T/B 触边
  均为 **0**；最小边距 L≥12 / R≥11 / T≥19 / B≥7px。
- 常数因子：补鞋后 char_scale_factor = 220 ÷ 423 = **0.5201**
  （补鞋前 220 ÷ 399 = 0.5514）。
- 接触表：sheet_hoodie_{idle,enter,pet,hold,fall,trash}_{dark,
  light}.jpg 已逐包目检（抠图干净、眼镜稳定、印花稳定、抽绳
  白色、trash cel 37 出手/cel 38 起无飞机、hold 手指稳定）。

## 待办

- 用户确认趴姿效果图后生产 wait（33 cel）+ 视需要同产趴姿
  enter 过渡；确认前 wait 保持旧包。
- Windows build.bat 编译 + 实机：idle 挥手/鞋裁切是否可接受、
  enter 抽绳重染痕迹、pet 拼接跳切、hold 拎帽拖拽、fall 落地
  恢复、trash 拖文件删文件纸飞机 2.22s 出手对位；不可接受项
  下轮重生成对应视频（本轮额度已用满 6 条）。

## wait 趴姿 + enter 过渡补齐（2026-12-11 下午，用户选 A 纯侧面）

定妆图 `hoodie_wait_prone_v2_a.png`（纯侧面趴、屏幕朝内、手机背面
朝观众、双脚翘起、抽绳白色）用户确认。生成 2 条视频
（wait 1152×768 横版 / enter 640×1168 竖版，各 10s），生产脚本
`~/petv3_work/hoodie_prone_build.py`，记录
`~/petv3_work/segments_hoodie_prone.json`。**hoodie 现 7/7 包全
B 版**，未提交 git，未经 Windows build.bat 编译/实机验证。

| pose | 帧数 | 源段（15fps） | 画布 | scale | 播放 |
|---|---|---|---|---|---|
| wait | 33 | wait_prone 片 46–78 趴姿横握手机、双脚晃、头微点 | 475×331 | S=0.4018（头宽对齐 idle 176px） | 66ms ping-pong ≈4.3s |
| enter | 26 | enter_prone 片 24–78 站立掏手机→蹲下（21 cel）+ 溶解入趴姿（5 cel） | 475×391 | S=0.3050（头宽对齐） | 48ms ≈1.25s |

- **wait scale 按头宽锚定**（非站立高）：idle 头宽 176px ÷ wait
  源头宽中位 438px；显示尺寸约 247×172px（补鞋后因子 0.5201），
  基线并集底边 +8px 肘腹贴地，与站立共用地面线。帧内屏幕朝内、
  手机背面+三摄全程稳定，脸纯侧面不变形，无镜像问题。
- **enter 拼接原因**：enter 源片趴下尾段人物方向与 wait 相反
  （头右脚左）且镜头拉远人物骤小，两端 scale 不可兼得；故取
  站立→蹲下 21 cel + 5 cel 溶解（t=0.25/0.45/0.65/0.85/0.97，
  趴姿自上方 10px 落定）入 wait 首帧。倒放即趴姿溶解回蹲姿起身。
  溶解段双影在 48ms/cel 下为 240ms 过渡，实机观感待验。
- **enter 抽绳重染**：源片抽绳绿色，按新源片坐标（领口行带
  735–795 检峰、725–890 窄带）重染白色；站立段鞋被源画面下沿
  裁（与 idle/enter 旧口径一致）。
- enter 画布加宽至与 wait 同宽（475），站立人物居中、基线共用；
  运行时 idle↔enter↔wait 有质心补偿 + 底边锚定，窗口随画布变宽。

自检：loader 模拟 7 角色 49 包帧数/序号/画布一致（hoodie
30/26/48/36/66/33/47）；wait+enter 双阈值（>100/>25）边缘触边
均为 0（wait 最小边距 L22/R22/T20/B7，enter L23/R30/T20/B5）；
接触表 sheet_hoodie_{wait,enter}_{dark,light}.jpg 目检通过
（手机背面稳定、侧脸不变形、抽绳白色、溶解末帧近纯趴姿）。

实机待验：wait 趴姿显示尺寸与 Dock/气泡空间关系、enter 溶解
双影观感、wait↔idle 倒放起身、贴屏幕左右边缘时宽画布钳制。

## 补鞋修复（2026-12-11 下午，实机反馈「脚不显示」）

根因是资产不是运行时裁切：idle/pet/trash/enter 站立段源取景把
白鞋裁在画面下沿外（idle 仅末帧有鞋），生产时基线锚在裤脚，
实机整鞋消失；运行时 FitContainBottomCenter 等比底锚无裁切，
其余六只脚完整。修复不用视频额度：以 idle 末帧完整白鞋为供体，
按每帧裤脚区间缩放对位嫁接 idle(30)/pet(48)/trash(47)/
enter 站立段(0–20)，画布向下扩展（idle 399→423、pet 393→415、
trash 396→420、enter 369→391）；hold/fall/wait 鞋完整，画布顶部
等比垫高（+24/+25/+19，enter 溶解段 21–25 同样顶垫），全包
增高比 ≈1.060，常数因子 220÷423=0.5201，各包相对显示尺寸与
地面线不变。hoodie trash prop start_y 0.36→0.34 对位出手。
base 图 hoodie_idle/trash 同步嫁接、hold/fall 顶垫。
自检：loader 模拟 49 包一致；底边距恒 8px **仅嫁接帧**
（idle/pet/trash 全帧、enter 站立段 0–20；enter 溶解段 21–25
为 5–9px、wait 恒 7px、hold/fall 随姿势变化，均非嫁接帧）、底部白鞋
像素每帧 ≥797；接触表目检鞋与裤脚衔接自然。嫁接鞋为静态
供体，站立/蹲姿脚掌不动与表演一致；彻底重生成仍可下轮做，
非必需。未做 Windows 实机验证。

## 审查修复（2026-12-11，补鞋批审查 B1 + 顺手项）

- **B1 idle cel29 双鞋**：idle 末帧原本有完整白鞋，补鞋嫁接无差别
  执行后原鞋+嫁接鞋上下两双。cel29 改以 cel28 替代（md5 一致），
  ping-pong 末端多停一帧；idle 全帧底边距恒 8px、底部 40 行白像素
  1353–1384 无离群（修复前 cel29 双鞋白像素显著偏高）。
- **trash 踝部残留**：45/47 帧（26/27 本无）原鞋尖白块 + 嫁接供体
  黑横带在裤脚与嫁接鞋之间露头。逐帧擦除原鞋尖/黑带，裤脚按
  参考行轮廓向下延伸至鞋舌衔接（纸飞机中心区不动，cel11 双腿被
  纸飞机连通、借 cel10 腿区间）；base 图 hoodie_trash.png 同步。
  复检 trash 全帧底边距恒 8px、白鞋→黑带→白鞋的双鞋行序消失。
- **接触表重出**：sheet_hoodie_{idle,enter,pet,hold,fall,wait,
  trash}_{dark,light}.jpg 全部按当前资产重出（此前为补鞋前画布）。
- 上文画布/因子表格已回填补鞋后现值；「底边距恒 8」口径修正为
  仅嫁接帧（见补鞋节自检）。

## 改名后记（2026-12-11）
用户定名：卫衣少年→贝贝、出海少女→小美、白衣剑仙→剑仙（蕉蕉/墨墨/老哲/布里茨保留）。显示名已全仓替换（i18n 中英 Beibei/Xiaomei/Jianxian、设置页角色卡、介绍页+全家福胶囊、菜单头部、帮助手册、README）；内部 id（hoodie/voyage/xianjian）不变，历史记录保留原名。
