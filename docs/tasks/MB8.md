---
id: MB8
title: HDR 天空盒与 IBL 按中位亮度自动曝光
version: main
status: review
owner: claude
updated: 2026-12-01T22:10:21+08:00
link: MagicBlocks/src/primitives/equirect.cpp；MagicBlocks/src/primitives/ibl.cpp（MB6/MB7 真机验证发现）
---

## 验收
单测通过：中位亮度 0.02 的暗场景经 auto exposure 烘出的面平均 >= 120/255，且全黑场景回落不产生 NaN；真机 ladybrand 背景视口平均亮度 >= PNG 路径的 50%，qwantani 不整片饱和

## 记录
- 2026-12-01T21:49:56+08:00 -: created
- 2026-12-01T21:50:09+08:00 claude: claim
- 2026-12-01T22:10:21+08:00 claude: review
