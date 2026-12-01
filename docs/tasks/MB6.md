---
id: MB6
title: 天空盒显示改为从 HDR 环境生成并走现有 SkyPass 反射管线
version: main
status: review
owner: claude
updated: 2026-12-01T21:37:29+08:00
link: MagicBlocks/src/primitives/sky.cpp；MagicBlocks/shaders/slang/sky.slang；MagicBlocks/include/magicblocks/primitives/sky.h
---

## 验收
真机选择天空盒后背景正常显示（截图非纯色、面边界无接缝），太阳区域亮区面积小于旧 PNG 路径的 50%，且 SkyPass 描述符仍由反射产出、无新增手写 binding

## 记录
- 2026-12-01T20:21:40+08:00 -: created
- 2026-12-01T21:22:23+08:00 claude: claim
- 2026-12-01T21:37:29+08:00 claude: review
