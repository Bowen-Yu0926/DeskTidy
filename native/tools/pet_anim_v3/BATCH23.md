# 第 2+3 批 + 代码摘除记录（2026-12-09）

## 第 2 批

### 蝴蝶（voyage 等待）
- 独立 sprite：`native/assets/pets/props/prop_butterfly.png`（168px，u2net 抠图），
  同目录还有 `prop_plane.png`（纸飞机）、`prop_ball.png`（纸团）。
- 运行时（pet_window.cpp）：`StampOverlayProps` 在 Present 的 DIB 上以预乘空间
  盖印（两个渲染路径共用）；蝴蝶走 Lissajous 8 字（x=sin φ、y=sin 2φ），
  φ 在 Tick 里积分推进、永不重置；env 包络 1.1s 飞入（从右上角轨迹连续地
  收敛到 8 字）、0.9s 飞出；翅膀用宽度正弦压扁模拟扇动；她轻扑相位
  （wait 循环约 5.15s 周期内 2.6–3.5s 窗口）蝴蝶加速 1.6× 并向外躲开。

### 等待进入/退出过渡（enter 姿势，一次性序列，退出倒放）
| pose | 段 | cel | 画布 |
|---|---|---|---|
| hoodie_enter（掏手机） | 视频 3.2–4.9s | 26 | 540×376 |
| xianjian_enter（倚树坐下） | 视频 3.2–5.2s | 30 | 249×400 |
| voyage_enter（注意到蝴蝶抬头） | 视频 4.0–5.6s | 24 | 430×360 |

运行时：`BeginRestEnter/ExitRest/FinishEnterSeq` 状态机——EnterWait/
EnterSleep（剑仙）先播 enter 正放，播完切循环段，state_until 覆盖两段；
退出（到期/光标唤醒）播 enter 倒放再回 idle。与 layer C 的 150ms 姿势
溶解不叠加（enter 不在 calm 名单，硬切进 enter 首帧≈idle 站姿）。

## 第 3 批（本轮完成的部分）

### 摸摸（pet 姿势，替代已删除的 play；EnterPet 入口，旧 EnterHappy 已改名）
| pose | 段 | cel | 表演 |
|---|---|---|---|
| hoodie_pet | 4.67–7.87s | 48 | 手摸头、耳红、眼镜滑到鼻尖、手撤后推眼镜、大笑定格 |
| voyage_pet | 1.2–4.4s | 48 | 手把草帽按到盖眼、推回、扶帽咯咯笑 |
| xianjian_pet | 0.93–4.13s | 48 | 侧目躲闪→闭眼默许→背手忍耐；爱心改小叶子（Paint 里换画法） |

66ms/cel 一次性正放、播完停末帧，EnterPet 的 3s 计时回 idle。
注：hoodie/voyage 帧里有一只"用户的手"入画摸头——三个视频一致的
设计语言（点击=手摸下去），接触表已确认可读、造型无漂移。

### 拖拽 / 甩出 / 文件删除——运行时就绪，人物新帧未生成（见"还剩什么"）
- hold：保留旧帧 + 已有速度驱动摆动，未破坏。
- fall：AdvanceFrames 已改一次性正放（v3 角色 66ms/cel、停末帧、物理
  落地接回 idle），等新帧装入即生效；当前仍是旧单帧/稀疏帧。
- trash：人物帧仍是旧包（一次性播放逻辑原有）；纸飞机/纸团独立小图 +
  真轨迹已上线（StampOverlayProps 内：飞机弧线、纸团抛物线，按 facing
  方向，trash 开始后 0.55–1.95s 飞行）；剑仙是金色光尘粒子（同通道
  程序绘制，对应"挥剑化光尘"，人物挥剑帧未生成）。

## 代码摘除（同批完成，两个子任务分工 pet_window 与其余文件）
- 删除：walk 姿势与 walking_ 状态、wander（AutoWander/pet.json 字段/
  app 与设置桥/python_layout_sync 同步）、follow_cursor（成员/菜单/
  物理块）、climb/perch/ledge 全套（pet_ledges.cpp/.h 已删文件、
  CMake 已摘）、hide 动作（菜单/SetOnHide/app 接线）、独立 sleep
  （非剑仙不加载 sleep 包、菜单/设置/久置随机路径全删；sleep 只作
  剑仙等待）、play/happy（改名 pet、EnterHappy→EnterPet、happy_active_
  删除）、pet_actions 设置体系（EnabledActions/SettingsActionOptions/
  app 桥/settings ext 与 HTML 勾选 UI 全删）。
- 兼容：旧 pet.json 的已删字段/动作列表加载时忽略，不崩。
- 全仓 grep（src/ + CMakeLists + settings.html）验证为 0：
  wander、follow_cursor、AutoWander、climb、perch、pet_ledges、
  SettingsActionOptions、EnabledActions。"hide" 仅剩其它窗口自己的
  hide 按钮（与宠物无关）。INTERACTIONS.md 里"去掉的"清单文字不在此列。
- 小残留：python_layout_sync 里 enabled_actions 的布局同步未动（原生
  侧已不读不写，无害）；settings.html 有两段无元素使用的 .pc-actions
  CSS 死样式（无害）。

## 验证
- loader 规则点数：enter 26/24/30、pet 48/48/48，安装脚本自检 OK。
- 接触表（sheet_*_dark.jpg 同目录）逐张看图：造型一致、边缘干净、
  帧间不跳；六段全部过关（voyage enter 表情偏"疑惑抬头"，可接受；
  xianjian_pet 中段剑收入腰间，动态里读作收剑背手，可接受）。
- pet_window.cpp/.h 括号配平 0 差；其余摘除文件大括号净差与 HEAD 一致；
  settings.html 的 script 经 node --check。
- **未做 Windows 编译验证**（Linux 无 Win SDK）。本批动了 app.cpp、
  CMakeLists 和 pet_window 大量代码，务必在 Windows 跑 native/build.bat
  并实机验：idle↔等待的 enter 正放/倒放、蝴蝶飞入飞出、摸摸三段表演、
  trash 时纸飞机/纸团轨迹。

## 还剩什么
1. hold/fall/trash 三个交互 ×3 角色的人物新帧视频（9 段）——本轮
   用户消息的视频额度（6 段）已用于 3 段 enter + 3 段摸摸；这 9 段
   需后续消息分两批生成（运行时机制全部就绪，帧到即装）。
2. Windows 实机编译 + 验收（见上）。
