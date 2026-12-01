---
id: MB5
title: 接入 EXR 派生的 Radiance HDR 资产与 RGBE 解码
version: main
status: review
owner: claude
updated: 2026-12-01T21:21:38+08:00
link: E:/workspace/myspace/RayTracing/_install/bin/res/hdrs/*.exr；PbrViewer/tools/t27_build_hdr_from_exr.py
---

## 验收
新增 magicblocks_l3_hdr_test 通过（RLE 与平坦两种编码、已知样本 max 线性亮度在容差内）；assets.lock.json 收录 4 个 res/hdr/<场景>.hdr 且 tools/fetch-assets.ps1 校验通过

## 记录
- 2026-12-01T20:21:33+08:00 -: created
- 2026-12-01T21:10:12+08:00 claude: claim
- 2026-12-01T21:21:38+08:00 claude: review
