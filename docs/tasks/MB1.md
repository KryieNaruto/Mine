---
id: MB1
title: 引擎渲染节拍支持帧率上限（60–240，默认 120）
version: main
status: done
owner: claude
updated: 2026-12-02T08:51:31+08:00
link: MagicBlocks/android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt:1533 renderLoopBody; :1927 FRAME_BUDGET_MS
---

## 验收
EngineSurfaceView.renderLoopBody 按 targetFps 计算休眠（默认 120，夹取 60–240），applyTargetFps 返回生效值且不重建交换链

## 记录
- 2026-12-01T19:57:00+08:00 -: created
- 2026-12-01T19:57:53+08:00 claude: claim
- 2026-12-01T20:04:07+08:00 claude: review
- 2026-12-02T08:51:31+08:00 claude: done
