---
id: MB7
title: IBL 辐照度/预滤波改从 HDR 输入计算并保留高频
version: main
status: review
owner: claude
updated: 2026-12-01T21:43:16+08:00
link: MagicBlocks/src/primitives/ibl.cpp；MagicBlocks/include/magicblocks/primitives/ibl.h
---

## 验收
新增单测：对含 3° 小太阳的合成 HDR，预滤波 mip0 峰值亮度 >= 输入峰值的 80% 且亮斑角宽 >= 2°；真机切天空盒后 IBL 上传成功、材质反射可见，输出仍为 RGBA8

## 记录
- 2026-12-01T20:21:55+08:00 -: created
- 2026-12-01T21:33:59+08:00 claude: claim
- 2026-12-01T21:43:16+08:00 claude: review
