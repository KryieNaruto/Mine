// MagicBlocks SDK —— L2 scene 内部实现声明(G3:本目录不得出现 Vk*)
#pragma once

#include <memory>

#include "magicblocks/scene/feature.h"
#include "magicblocks/scene/recorder.h"
#include "magicblocks/scene/render_graph.h"
#include "magicblocks/scene/scene.h"
#include "magicblocks/scene/submit_queue.h"

namespace magicblocks::scene {

// S1:场景节点树。NodeId 单调不复用;快照按 id 升序。
std::unique_ptr<IScene> create_scene();

// S2:提交队列。排序稳定、量化键、相机驱动透明距离。
std::unique_ptr<ISubmitQueue> create_submit_queue();

// S3:渲染图。**工厂已在公共头** magicblocks/scene/render_graph.h 里声明
// (create_render_graph),这里不再重复 —— 两处各写一份签名,迟早会漂移成
// "公共头说 A、实现按 B 编译",而链接期只报 undefined symbol,指不到根因。
//
// 其余 S1/S2/S9 的工厂仍是内部入口:它们背后还没有对应的公共可驱动 API
// (IScene / ISubmitQueue / IRenderFeatureRegistry 的公开入口另行安排),
// 现在就搬出去等于凭空做出半条抽象链。搬的条件与 S3 一样:
// **接口公开了 + 能从上到下真的驱动**,否则"公开了却造不出来"仍是断链。

// S9:渲染特性注册表。注册序即录制序。
std::unique_ptr<IRenderFeatureRegistry> create_feature_registry();

}  // namespace magicblocks::scene
