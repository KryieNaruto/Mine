---
id: MB9
title: 抽象 SkyBox 类：HDR → 六面显示贴图 + IBL
version: main
status: review
owner: claude
updated: 2026-12-02T09:05:39+08:00
link: MagicBlocks/include/magicblocks/primitives/sky_box.h；MagicBlocks/src/android/scene_renderer.cpp
---

## 验收
新增 primitives::SkyBox：load(dir,base) 同名 .hdr 优先、否则六面 PNG；from_hdr_file 自动完成 RGBE 解码→六面 RGBA8 显示贴图 + IBL 浮点源；build_ibl 生成辐照度/预滤波。SceneRenderer::set_sky_box 改用 SkyBox 并删除 load_cube_faces_to_environment。构建与单测通过，真机天空显示与反射与改造前等价。

## 记录
- 2026-12-02T08:53:12+08:00 -: created
- 2026-12-02T09:05:39+08:00 claude: review
