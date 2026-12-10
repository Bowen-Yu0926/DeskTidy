# hoodie_wait（玩手机）重做记录（2026-12-10）

用户反馈旧版玩手机“有点丑”，已重做并装入 assets。**后续任何重装
（包括紧凑画布统一）必须用下面的新片源复现，不要用旧视频覆盖回去。**

## 新片源（唯一有效来源）

- 视频：`native/tools/pet_anim_v3/videos/media-generation-hoodie-wait-phone-v2-0-6c2f549e-90e0-4bee-b542-973b5e040706.mp4`
  （10.0s，定妆图 refs/media-generation-hoodie-3d-ref-0-*.webp 为参考生成，本轮只生成了这 1 段）
- 旧片源（已废弃，禁止用它重装 hoodie_wait）：
  `videos/media-generation-hoodie-wait-phone-0-89e8021d-978f-41e1-98c3-f565a726ae51.mp4`（旧选段 4.0–6.4s）

## 选段与抽帧参数（build_frames.py 的 job `hoodie_wait_v2`）

- 抽帧：ffmpeg 15fps（共 150 帧）
- 选段：start_frame = 60，即 **4.0s–6.4s**，36 cel，stride 1，mode = loop
  （pick_window 在 t_range (3.9, 4.3) 内按 drift+端点差选出，score 0.2599；
  内容为安静看屏 → 闭眼被逗笑 → 回落，运行时 66ms ping-pong）
- 抠图：u2net(onnx) alpha → clean_alpha（默认曲线 + 连通域过滤）→ 背景色去污染
- 对齐：每序列单一全局仿射（中位 alpha bbox），scale = 0.365，
  当前画布 540×376、脚底基线对齐（off_y = ch-3）
  —— 画布规格将被“并集 bbox + 5% 边距”紧凑画布任务统一替换，替换时请
  从本记录的新片源 + 上述选段重新 process，不要动 assets 里的旧视频帧。

## 旧版诊断（丑在哪，整段普遍存在）

- 眼镜：全程倾斜且逐帧加重，中段起明显滑落到鼻尖（旧帧 18 眼镜左低右高、半耷眼皮）
- 表情：前 2/3 眼神向下斜瞟、半睁半闭，是“呆滞/犯困”而不是沉浸看手机；只有末段闭眼笑成立
- 头倾：头随段落单调向一侧越倾越僵，ping-pong 播起来像脖子歪着来回
- 手机：一块黑色长方块斜贴在胸前，单手捏着，无屏幕、无双手捧持感，还遮住卫衣 logo
- （对照）新版：眼镜全程水平端正、头正位仅目光下移、双手捧机屏幕发亮有图标、
  表情是乖巧微笑 → 闭眼大笑，逐项均明显优于旧版，已看图确认后装入。

## 装入结果

- assets/pets/hoodie_wait_0..35.png 共 36 张，540×376，序号无缺口（已核对）
- 新版接触表：sheet_hoodie_wait_v2_dark.jpg；新旧对比：sheet_hoodie_wait_compare_old_new.jpg
- 未改任何代码，未提交。
