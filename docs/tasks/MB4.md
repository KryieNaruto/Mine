---
id: MB4
title: 修复天空盒选择失败：反射系统把同号异类 binding 误判为自相矛盾
version: main
status: review
owner: claude
updated: 2026-12-01T21:07:50+08:00
link: MagicBlocks/src/backend/vulkan/vulkan_pipeline.cpp:1325-1362；设备 logcat 2026-12-01 20:09
---

## 验收
新增单测覆盖 VS(UBO)+FS(sampler) 共用 set0/binding0 时管线必须建成功；真机选 ladybrand_heritage_house_1k 后 logcat 无「声明成了两种类型」且 MB_PERF status 出现 ibl=skybox

## 记录
- 2026-12-01T20:21:27+08:00 -: created
- 2026-12-01T20:22:12+08:00 claude: claim
- 2026-12-01T21:07:50+08:00 claude: review
