# 第 1 批生产记录（idle + 等待，2026-12-09）

管线：`build_frames.py`（视频 15fps 抽帧 → u2net(onnx) 抠图 → alpha 清理
（曲线+最大连通域+背景色去污染）→ 每序列单一全局仿射（中位 alpha 包围盒）
对齐到该 pose 原有画布规格 → PNG cel 序列）。接触表 sheet_*_dark.jpg 同目录。

| pose | 视频段 | cel | 画布 | 运行时 |
|---|---|---|---|---|
| hoodie_idle | 3.73–5.73s 眨眼+头微倾 | 30 | 314×376 | 66ms ping-pong |
| voyage_idle | 5.2–7.2s 睁眼轻晃+眨眼（1.07s 段有吹气白雾特效，弃用） | 30 | 295×376 | 66ms ping-pong |
| xianjian_idle | 1.6–3.6s 闭目克制轻晃 | 30 | 295×376 | 66ms ping-pong |
| hoodie_wait（玩手机） | 4.0–6.4s 低头看屏→被逗笑 | 36 | 540×376 | 66ms ping-pong |
| voyage_wait（抓蝴蝶） | 0.93–3.73s 视线跟随+抬手轻扑（无蝴蝶入帧，浮点杂质已被连通域过滤） | 40 | 430×360 | 66ms ping-pong |
| xianjian_sleep（倚树睡） | 4.27–6.87s 坐倚树干，点头下沉→惊醒→再沉 | 40 | 249×400 | 66ms ping-pong |

walk：3 个视频已生成（videos/ 内），按最终范围**未装入** assets。
运行时改动（pet_window.cpp）：上述 pose 间隔 66ms、idle/wait 加入 ping-pong、
剑仙 sleep 解除定格、idle/wait 与剑仙 sleep 关闭 crossfade（真帧直播）。
未做 Windows 编译验证。
