// MagicBlocks UI 消费层测试 —— spec §10 验收门在单元层的落地
//
// 每组测试对应一条设计条文,失败信息里带条文编号,便于回溯:
//   Router.*         spec §4 唯一入口 / IStateStore 退出保存重进恢复
//   Input.*          spec §7 三层仲裁顺序、手势统一、事件不丢
//   Hud.*            spec §8 最小控件集、命中优先于工具/相机
//   Perf.*           spec §6 G1/G2/G3/G5/G6 门槛与**非静默**降级
//   Presenter.*      spec §5.1 P1~P5、§5.2 阶段顺序、§5.4 禁止事项
//   Offscreen.*      spec §5.5 离屏路径 + §10 验收门 5(golden)
//   UiApp.*          装配后的整链行为(G7 切后台、旋转)
//
// 纪律(与 L0 测试一致):缺 SwiftShader 时**失败**不 SKIP;不静默降级。
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "backend/vulkan/vulkan_render_device.h"
#include "backend/vulkan/vulkan_target.h"
#include "backend/vulkan/vulkan_ui_overlay.h"
#include "core/image_io.h"
#include "magicblocks/device/render_device.h"
#include "ui_offscreen_support.h"
#include "magicblocks/ui/hud.h"
#include "magicblocks/ui/input.h"
#include "magicblocks/ui/perf.h"
#include "magicblocks/ui/scene_frame.h"
#include "magicblocks/ui/router.h"
#include "magicblocks/ui/ui_app.h"
#include "ui/offscreen_target.h"
#include "ui/ui_app_internal.h"

namespace mb = magicblocks;
namespace ui = magicblocks::ui;
namespace dev = magicblocks::device;

namespace {

// ---------------------------------------------------------------- 假出口

// 记录"谁收到了什么事件"的工具出口(②层)。
class RecordingTool final : public ui::IToolSink {
 public:
  bool active = false;
  int events = 0;
  bool consume = true;
  bool tool_active() const override { return active; }
  bool on_input(const dev::InputEvent&) override {
    ++events;
    return consume;
  }
};

// 记录事件的相机出口(③层)。
class RecordingCamera final : public ui::ICameraSink {
 public:
  int events = 0;
  bool consume = true;
  bool on_input(const dev::InputEvent&) override {
    ++events;
    return consume;
  }
};

// 可控的 ISceneFrameSink:记录 acquire/submit/present 次数,并注入失败。
class FakeSink final : public ui::ISceneFrameSink {
 public:
  int acquires = 0;
  int submits = 0;
  int presents = 0;
  bool is_ready = true;
  bool fail_acquire = false;
  bool fail_submit = false;
  bool fail_present = false;
  int submit_passes = 0;
  ui::SinkStatus status = ui::SinkStatus::NeedRebuild;

  dev::Extent2D extent() const override { return dev::Extent2D{320, 240}; }
  dev::Format format() const override { return dev::Format::RGBA8_UNORM; }
  bool ready() const override { return is_ready; }

  bool acquire_image(ui::SinkImage* out) override {
    ++acquires;
    if (fail_acquire) return false;
    out->id = static_cast<std::uint64_t>(acquires);
    out->extent = extent();
    out->format = format();
    out->valid = true;
    return true;
  }
  bool submit_frame(mb::resources::ICommandList&) override {
    ++submits;
    return !fail_submit;
  }
  bool present_image(const ui::SinkImage&) override {
    ++presents;
    return !fail_present;
  }
  ui::SinkStatus last_status() const override { return status; }
};

// 最小命令列表桩:只记录"有没有被提交过",不真的编码任何命令。
// 真实的 VulkanCommandList 需要设备,单测里用不上。
class FakeCommandList final : public mb::resources::ICommandList {
 public:
  int submits = 0;
  ui::u32 command_count() const override { return static_cast<ui::u32>(commands); }
  int commands = 0;
  bool recording() const override { return true; }
  bool in_pass() const override { return false; }
  void reset() override { commands = 0; }
  mb::resources::Status submit_and_wait() override { ++submits; return {}; }
  // 替身没有真实管线可查:返回 0 表示"无约束",与 NullCommandList 同一口径。
  mb::resources::u32 push_constant_stage_mask() const override { return 0; }

  mb::resources::Status bind_pipeline(mb::resources::IPipeline*, ui::u64) override { return {}; }
  mb::resources::Status bind_vertex_buffer(const mb::resources::ResourceId&, ui::u32,
                                           ui::u64) override {
    return {};
  }
  mb::resources::Status bind_index_buffer(const mb::resources::ResourceId&,
                                          mb::resources::IndexFormat, ui::u64) override {
    return {};
  }
  mb::resources::Status draw(const mb::resources::DrawArgs&) override { return {}; }
  mb::resources::Status draw_indexed(const mb::resources::DrawArgs&) override { return {}; }
  mb::resources::Status draw_instanced(const mb::resources::DrawArgs&) override { return {}; }
  mb::resources::Status push_constants(ui::u32, ui::u32, ui::u32, const void*) override {
    return {};
  }
  mb::resources::Status set_viewport(const mb::resources::Viewport&) override { return {}; }
  mb::resources::Status set_scissor(const mb::resources::ScissorRect&) override { return {}; }
  // P0 命令 12 的测试替身:记下 (texture, sampler, slot),便于用例断言"确实绑了"。
  struct SampledBind {
    mb::resources::ResourceId texture;
    mb::resources::ResourceId sampler;
    ui::u32 slot = 0;
  };
  std::vector<SampledBind> sampled_binds;
  // t26:uniform buffer 绑定的替身记录。
  struct UniformBind {
    mb::resources::ResourceId buffer;
    ui::u32 binding = 0;
  };
  mb::resources::Status bind_sampled_texture(const mb::resources::ResourceId& texture,
                                             const mb::resources::ResourceId& sampler,
                                             ui::u32 slot) override {
    sampled_binds.push_back({texture, sampler, slot});
    ++commands;
    return {};
  }
  // sync_resources():立方体贴图落地时给 ICommandList 新增的纯虚函数。
  //
  // 这里**刻意不写成空实现 `return {}`**:那会让用例在"假前提"上跑 —— 看起来
  // 资源同步成功了,其实本 Fake 根本没有句柄→指针的反查表需要刷新。
  // 按该函数的契约,正确语义是"记录被调用过、供断言用":
  //   * 契约规定它**不是一条命令**,不计入 command_count();
  //   * 契约规定它不改变命令流,所以这里也不动任何其它状态;
  //   * 返回值明确表示"此替身不支持资源同步"(Unsupported),调用方如果真在
  //     录制路径上依赖它,会立刻看到失败,而不是静默通过。
  mb::resources::Status sync_resources() override {
    ++sync_resources_calls;
    return mb::resources::Status::Unsupported(
        "FakeCommandList 是测试替身,没有资源登记表,不支持 sync_resources()");
  }
  int sync_resources_calls = 0;
  // 命名槽位表(descriptorSlots)的三条命令:替身只记录"被调用过",不做真绑定。
  mb::resources::Status bind_sampled_cube(const mb::resources::ResourceId& cube,
                                          const mb::resources::ResourceId& sampler,
                                          ui::u32 binding) override {
    cube_binds.push_back({cube, sampler, binding});
    ++commands;
    return {};
  }
  mb::resources::Status bind_sampled_texture_at(const mb::resources::ResourceId& texture,
                                                const mb::resources::ResourceId& sampler,
                                                ui::u32 binding) override {
    named_texture_binds.push_back({texture, sampler, binding});
    ++commands;
    return {};
  }
  // descriptor_slot_kind:替身没有描述符集布局 —— 如实返回 false(查不到就是查不到)。
  bool descriptor_slot_kind(ui::u32, mb::resources::DescriptorKind*) override { return false; }
  // t26:uniform buffer 绑定。替身只记录被调用过。
  mb::resources::Status bind_uniform_buffer(const mb::resources::ResourceId& buffer,
                                            ui::u32 binding) override {
    uniform_binds.push_back({buffer, binding});
    ++commands;
    return {};
  }
  std::vector<SampledBind> cube_binds;
  std::vector<SampledBind> named_texture_binds;
  std::vector<UniformBind> uniform_binds;
  mb::resources::Status begin_pass(const mb::resources::RenderPassDesc&) override { return {}; }
  mb::resources::Status end_pass() override { return {}; }
};


// 假场景(S1 桩),只记快照往返。
class FakeScene final : public ui::stub::IScene {
 public:
  ui::stub::SceneSnapshot data;
  int restores = 0;
  ui::stub::SceneSnapshot snapshot() const override { return data; }
  const std::vector<ui::stub::SceneNodeChange>& changes() const override { return changes_; }
  void clear_changes() override { changes_.clear(); }
  bool restore(const ui::stub::SceneSnapshot& s) override {
    ++restores;
    data = s;
    return true;
  }

 private:
  std::vector<ui::stub::SceneNodeChange> changes_;
};

// 空 FeatureHost 骨架(spec §4:本轮只有骨架)。
class ProbeFeature final : public ui::IFeatureHost {
 public:
  struct State {
    int enters = 0;
    int exits = 0;
    int updates = 0;
    bool got_scene = false;
  };
  explicit ProbeFeature(State* s) : s_(s) {}
  void on_enter(const ui::FeatureContext& ctx) override {
    ++s_->enters;
    s_->got_scene = ctx.scene != nullptr;
  }
  void on_exit() override { ++s_->exits; }
  void on_update(float) override { ++s_->updates; }
  bool on_input(const dev::InputEvent&) override { return false; }

 private:
  State* s_;
};

// 造一个指针事件。
dev::InputEvent pev(dev::InputEventKind k, float x, float y, std::int64_t t_us = 0,
                   std::uint32_t pointer = 0) {
  dev::InputEvent e;
  e.kind = k;
  e.position = {x, y};
  e.pointer_id = pointer;
  e.timestamp_us = t_us;
  return e;
}

ui::HudLayoutConfig test_hud_cfg() {
  ui::HudLayoutConfig c;
  c.margin_dp = 8.f;
  c.row_height_dp = 32.f;
  c.button_width_dp = 80.f;
  c.gap_dp = 6.f;
  c.panel_padding_dp = 6.f;
  return c;
}

ui::DisplayInfo test_display() { return ui::DisplayInfo{480, 320, 1.f}; }

}  // namespace

// ================================================================ Router(spec §4)

TEST(ui_Router, HomeScreenThenPushPop) {
  ui::Router r;
  ProbeFeature::State st;
  r.register_feature(ui::FeatureRegistration{ui::FeatureId("alpha"),
                                            [&st]() { return std::make_unique<ProbeFeature>(&st); }});
  ASSERT_EQ(r.feature_count(), 1u);
  EXPECT_TRUE(r.current().empty()) << "初始必须在 HomeScreen(spec §4)";

  EXPECT_EQ(r.push(ui::FeatureId("alpha")), ui::RouteAction::Pushed);
  EXPECT_EQ(r.current().value, "alpha");
  EXPECT_EQ(st.enters, 1);

  EXPECT_EQ(r.pop(), ui::RouteAction::Popped);
  EXPECT_TRUE(r.current().empty()) << "pop 后回 HomeScreen";
  EXPECT_EQ(st.exits, 1);

  EXPECT_EQ(r.pop(), ui::RouteAction::Failed) << "空栈再 pop 必须明确失败,不能静默";
}

TEST(ui_Router, UnknownFeatureFails) {
  ui::Router r;
  EXPECT_EQ(r.push(ui::FeatureId("does-not-exist")), ui::RouteAction::Failed);
  EXPECT_TRUE(r.current().empty());
}

TEST(ui_Router, SwitchBetweenFeaturesExitsOldFirst) {
  ui::Router r;
  ProbeFeature::State a, b;
  r.register_feature(ui::FeatureRegistration{ui::FeatureId("a"),
                                            [&a]() { return std::make_unique<ProbeFeature>(&a); }});
  r.register_feature(ui::FeatureRegistration{ui::FeatureId("b"),
                                            [&b]() { return std::make_unique<ProbeFeature>(&b); }});
  ASSERT_EQ(r.push(ui::FeatureId("a")), ui::RouteAction::Pushed);
  ASSERT_EQ(r.push(ui::FeatureId("b")), ui::RouteAction::Pushed);
  // 玩法间切换必须走"退出旧的再进新的",不能两个玩法同时活着
  EXPECT_EQ(a.exits, 1);
  EXPECT_EQ(a.enters, 1);
  EXPECT_EQ(b.enters, 1);
  EXPECT_EQ(r.current().value, "b");
}

TEST(ui_Router, ExitSavesStateAndReenterRestores) {
  ui::Router r;
  FakeScene scene;
  ui::MemoryStateStore store;
  r.set_state_store(&store);
  r.set_context(ui::FeatureContext{&scene, nullptr, test_display()});

  ProbeFeature::State st;
  r.register_feature(ui::FeatureRegistration{ui::FeatureId("f"),
                                            [&st]() { return std::make_unique<ProbeFeature>(&st); }});

  // 第一次进入后场景里有一个节点;退出时必须被存下来
  ASSERT_EQ(r.push(ui::FeatureId("f")), ui::RouteAction::Pushed);
  ui::stub::NodeSnapshot n;
  n.id = 11;
  n.parent = ui::stub::kInvalidNode;
  n.name = "root";
  scene.data.nodes.push_back(n);
  ASSERT_EQ(r.pop(), ui::RouteAction::Popped);
  EXPECT_EQ(store.size(), 1u) << "退出时必须保存场景状态(spec §4 IStateStore)";

  // 重进:内存里的快照被恢复(spec §4「存内存为主」)
  scene.data.nodes.clear();
  ASSERT_EQ(r.push(ui::FeatureId("f")), ui::RouteAction::Pushed);
  EXPECT_EQ(scene.restores, 1);
  ASSERT_EQ(scene.data.nodes.size(), 1u);
  EXPECT_EQ(scene.data.nodes[0].id, 11u) << "重进必须恢复节点树";
}

TEST(ui_Router, StateBlobRoundTrip) {
  ui::MemoryStateStore store;
  ui::StateBlob blob;
  ui::stub::NodeSnapshot n;
  n.id = 3;
  n.parent = 1;
  n.visible = false;
  n.transform.translation[0] = 1.5f;
  blob.scene.nodes.push_back(n);
  blob.tool_params = 0xDEADBEEFull;
  blob.has_camera = true;
  blob.camera[0] = 2.f;

  const std::string text = store.serialize(blob);
  ui::StateBlob back;
  ASSERT_TRUE(store.deserialize(text, &back)) << "序列化往返必须成功";
  ASSERT_EQ(back.scene.nodes.size(), 1u);
  EXPECT_EQ(back.scene.nodes[0].id, 3u);
  EXPECT_FALSE(back.scene.nodes[0].visible);
  EXPECT_EQ(back.tool_params, 0xDEADBEEFull);
  EXPECT_TRUE(back.has_camera);
  EXPECT_FLOAT_EQ(back.camera[0], 2.f);

  // 版本头不对:明确失败,不"尽力解析"
  EXPECT_FALSE(store.deserialize("GARBAGE 1\n", &back));
  EXPECT_FALSE(store.deserialize("", &back));
}

// ================================================================ Input(spec §7)

TEST(ui_Input, HudBeatsToolAndCamera) {
  ui::Hud hud;
  ui::build_minimal_hud(&hud, test_hud_cfg(), test_display());
  ui::InputRouter r;
  RecordingTool tool;
  RecordingCamera cam;
  tool.active = true;
  r.set_hud(&hud);
  r.set_tool(&tool);
  r.set_camera(&cam);

  // 找一个按钮的位置(顶栏按钮 = 有 label 的 Button)
  const ui::Control* btn = nullptr;
  for (const auto& c : hud.controls()) {
    if (c.kind == ui::ControlKind::Button) {
      btn = &c;
      break;
    }
  }
  ASSERT_NE(btn, nullptr);
  const float cx = btn->rect_px.x + btn->rect_px.w * 0.5f;
  const float cy = btn->rect_px.y + btn->rect_px.h * 0.5f;

  const auto owner = r.route(pev(dev::InputEventKind::PointerDown, cx, cy));
  EXPECT_EQ(owner, ui::InputOwner::Hud) << "①层 HUD 命中必须优先于工具与相机(spec §7)";
  EXPECT_EQ(tool.events, 0) << "HUD 命中后不得再下发给工具";
  EXPECT_EQ(cam.events, 0) << "HUD 命中后不得再下发给相机";
}

TEST(ui_Input, ToolBeatsCameraWhenActive) {
  ui::Hud hud;  // 空 HUD:不会命中
  ui::InputRouter r;
  RecordingTool tool;
  RecordingCamera cam;
  tool.active = true;
  r.set_hud(&hud);
  r.set_tool(&tool);
  r.set_camera(&cam);

  const auto owner = r.route(pev(dev::InputEventKind::PointerDown, 5.f, 150.f));
  EXPECT_EQ(owner, ui::InputOwner::Tool) << "②层工具激活时优先于相机(spec §7)";
  EXPECT_EQ(cam.events, 0);
}

TEST(ui_Input, CameraLastResort) {
  ui::Hud hud;
  ui::InputRouter r;
  RecordingTool tool;  // 未激活
  RecordingCamera cam;
  r.set_hud(&hud);
  r.set_tool(&tool);
  r.set_camera(&cam);
  const auto owner = r.route(pev(dev::InputEventKind::PointerDown, 5.f, 150.f));
  EXPECT_EQ(owner, ui::InputOwner::Camera) << "③层相机兜底(spec §7)";
  EXPECT_EQ(cam.events, 1);
}

TEST(ui_Input, UnclaimedPointerCountsAsDropped) {
  ui::Hud hud;
  ui::InputRouter r;
  r.set_hud(&hud);  // 没有工具/相机
  const auto owner = r.route(pev(dev::InputEventKind::PointerDown, 5.f, 150.f));
  EXPECT_EQ(owner, ui::InputOwner::Unrouted);
  EXPECT_EQ(r.stats().dropped, 1u) << "没人认领的事件必须被计数,便于发现仲裁有洞";
}

TEST(ui_Input, GesturesAreRecognizedOnce) {
  ui::InputRouter r;
  RecordingCamera cam;
  r.set_camera(&cam);
  ui::InputRouterConfig cfg;
  cfg.drag_threshold_dp = 6.f;
  r.set_config(cfg);

  // Tap:按下-抬起,位移小于阈值
  r.route(pev(dev::InputEventKind::PointerDown, 100.f, 100.f, 0));
  r.route(pev(dev::InputEventKind::PointerUp, 101.f, 101.f, 50'000));
  ASSERT_EQ(r.gestures().size(), 1u);
  EXPECT_EQ(r.gestures()[0].kind, ui::GestureKind::Tap);
  EXPECT_EQ(r.gestures()[0].owner, ui::InputOwner::Camera);

  // Drag:移动超过阈值
  r.route(pev(dev::InputEventKind::PointerDown, 100.f, 100.f, 0));
  r.route(pev(dev::InputEventKind::PointerMove, 140.f, 100.f, 10'000));
  r.route(pev(dev::InputEventKind::PointerUp, 140.f, 100.f, 20'000));
  ASSERT_EQ(r.gestures().size(), 2u);
  EXPECT_EQ(r.gestures()[1].kind, ui::GestureKind::Drag);
  EXPECT_FLOAT_EQ(r.gestures()[1].delta.x, 40.f);

  // LongPress:按住超过阈值时长
  r.route(pev(dev::InputEventKind::PointerDown, 50.f, 50.f, 0));
  r.route(pev(dev::InputEventKind::PointerUp, 50.f, 50.f, 800'000));
  ASSERT_EQ(r.gestures().size(), 3u);
  EXPECT_EQ(r.gestures()[2].kind, ui::GestureKind::LongPress);
}

TEST(ui_Input, PinchIsRecognized) {
  ui::InputRouter r;
  RecordingCamera cam;
  r.set_camera(&cam);
  // 两指按下,距离 100 → 拉大到 200
  r.route(pev(dev::InputEventKind::PointerDown, 100.f, 100.f, 0, 0));
  r.route(pev(dev::InputEventKind::PointerDown, 200.f, 100.f, 0, 1));
  r.route(pev(dev::InputEventKind::PointerMove, 50.f, 100.f, 10'000, 0));
  r.route(pev(dev::InputEventKind::PointerMove, 250.f, 100.f, 10'000, 1));
  r.route(pev(dev::InputEventKind::PointerUp, 250.f, 100.f, 20'000, 1));
  ASSERT_GE(r.gestures().size(), 1u);
  const auto& g = r.gestures().back();
  EXPECT_EQ(g.kind, ui::GestureKind::Pinch) << "双指距离变化必须识别为 Pinch(spec §7)";
  EXPECT_GT(g.scale, 1.5f);
  EXPECT_EQ(g.pointer_count, 2u);
}

TEST(ui_Input, EveryRoutedPointerIsCounted) {
  ui::Hud hud;
  ui::InputRouter r;
  RecordingCamera cam;
  r.set_hud(&hud);
  r.set_camera(&cam);
  for (int i = 0; i < 5; ++i) {
    r.route(pev(dev::InputEventKind::PointerDown, 10.f, 200.f));
    r.route(pev(dev::InputEventKind::PointerUp, 10.f, 200.f));
  }
  const auto& st = r.stats();
  EXPECT_EQ(st.events_total, 10u);
  EXPECT_EQ(st.routed_camera + st.routed_hud + st.routed_tool + st.unrouted, 10u)
      << "spec §7:每个事件都必须有归属,不许凭空丢";
}

TEST(ui_Input, OwnerDoesNotJumpMidGesture) {
  // 一根手指画到一半不能跳槽到相机(经典手势撕裂 bug)
  ui::InputRouter r;
  RecordingTool tool;
  RecordingCamera cam;
  tool.active = true;
  r.set_tool(&tool);
  r.set_camera(&cam);
  const auto d = r.route(pev(dev::InputEventKind::PointerDown, 100.f, 100.f));
  ASSERT_EQ(d, ui::InputOwner::Tool);
  const int camera_before = cam.events;
  tool.active = false;  // 工具中途失效
  r.route(pev(dev::InputEventKind::PointerMove, 110.f, 100.f));
  EXPECT_EQ(cam.events, camera_before) << "归属在按下时确定,移动不得改判到相机";
}

// ================================================================ Hud(spec §8)

TEST(ui_Hud, MinimalControlSetIsBuiltAndLaidOut) {
  ui::Hud hud;
  const auto n = ui::build_minimal_hud(&hud, test_hud_cfg(), test_display());
  EXPECT_EQ(n, hud.size());
  EXPECT_GE(n, 8u) << "最小控件集:面板 + 色板 + 滑条 + 按钮(spec §8)";

  bool has_panel = false, has_swatch = false, has_slider = false, has_button = false;
  for (const auto& c : hud.controls()) {
    switch (c.kind) {
      case ui::ControlKind::Panel: has_panel = true; break;
      case ui::ControlKind::Swatch: has_swatch = true; break;
      case ui::ControlKind::Slider: has_slider = true; break;
      case ui::ControlKind::Button: has_button = true; break;
      default: break;
    }
    // 布局后所有控件都必须有可见几何且在屏幕内
    EXPECT_FALSE(c.rect_px.empty()) << "控件 " << c.label << " 布局为空";
    EXPECT_GE(c.rect_px.x, 0.f);
    EXPECT_LE(c.rect_px.right(), static_cast<float>(test_display().width) + 0.5f);
  }
  EXPECT_TRUE(has_panel);
  EXPECT_TRUE(has_swatch);
  EXPECT_TRUE(has_slider);
  EXPECT_TRUE(has_button);
}

TEST(ui_Hud, PanelConsumesClicksSoNoLeakToCamera) {
  ui::Hud hud;
  ui::build_minimal_hud(&hud, test_hud_cfg(), test_display());
  // 底部面板内的空白处按下:必须由 Panel 消费(不算点到相机)
  const ui::Control* panel = nullptr;
  for (const auto& c : hud.controls()) {
    if (c.kind == ui::ControlKind::Panel) {
      panel = &c;
      break;
    }
  }
  ASSERT_NE(panel, nullptr);
  const float px = panel->rect_px.x + 2.f;
  const float py = panel->rect_px.y + 2.f;
  EXPECT_TRUE(hud.on_input(pev(dev::InputEventKind::PointerDown, px, py)));
}

TEST(ui_Hud, ButtonClickFiresOnce) {
  ui::Hud hud;
  ui::Control b;
  b.kind = ui::ControlKind::Button;
  b.label = "go";
  b.rect_px = ui::Rect{10.f, 10.f, 50.f, 30.f};
  int clicks = 0;
  b.on_click = [&clicks]() { ++clicks; };
  hud.add(b);

  EXPECT_TRUE(hud.on_input(pev(dev::InputEventKind::PointerDown, 20.f, 20.f)));
  EXPECT_TRUE(hud.on_input(pev(dev::InputEventKind::PointerUp, 22.f, 22.f)));
  EXPECT_EQ(clicks, 1);

  // 在别处抬起 = 取消点击(手指滑出)
  hud.on_input(pev(dev::InputEventKind::PointerDown, 20.f, 20.f));
  hud.on_input(pev(dev::InputEventKind::PointerUp, 300.f, 300.f));
  EXPECT_EQ(clicks, 1) << "滑出后抬起不应触发点击";
}

TEST(ui_Hud, SliderValueFollowsPointer) {
  ui::Hud hud;
  ui::Control s;
  s.kind = ui::ControlKind::Slider;
  s.rect_px = ui::Rect{0.f, 0.f, 100.f, 20.f};
  float last = -1.f;
  s.on_value_changed = [&last](float v) { last = v; };
  const auto id = hud.add(s);

  hud.on_input(pev(dev::InputEventKind::PointerDown, 25.f, 10.f));
  ASSERT_NE(hud.find(id), nullptr);
  EXPECT_NEAR(hud.find(id)->value, 0.25f, 1e-3f);
  hud.on_input(pev(dev::InputEventKind::PointerMove, 75.f, 10.f));
  EXPECT_NEAR(hud.find(id)->value, 0.75f, 1e-3f);
  EXPECT_NEAR(last, 0.75f, 1e-3f);
  // 越界被夹住
  hud.on_input(pev(dev::InputEventKind::PointerMove, 500.f, 10.f));
  EXPECT_FLOAT_EQ(hud.find(id)->value, 1.f);
}

TEST(ui_Hud, DrawIsDeterministic) {
  // 同一份 HUD 两次绘制必须产出**完全相同的图元序列**(命令流可复现的前提)
  ui::Hud hud;
  ui::build_minimal_hud(&hud, test_hud_cfg(), test_display());
  mb::ui::detail::Overlay2D o1, o2;
  o1.begin(ui::Rect{0, 0, 480, 320});
  hud.draw(o1);
  o1.end();
  o2.begin(ui::Rect{0, 0, 480, 320});
  hud.draw(o2);
  o2.end();
  ASSERT_EQ(o1.primitives().size(), o2.primitives().size());
  EXPECT_GT(o1.primitives().size(), 0u);
  for (std::size_t i = 0; i < o1.primitives().size(); ++i) {
    const auto& a = o1.primitives()[i];
    const auto& b = o2.primitives()[i];
    EXPECT_EQ(a.kind, b.kind);
    EXPECT_EQ(a.color, b.color);
    EXPECT_FLOAT_EQ(a.a.x, b.a.x);
    EXPECT_FLOAT_EQ(a.b.y, b.b.y);
  }
  EXPECT_EQ(o1.compute_stats().draw_calls, o2.compute_stats().draw_calls);
}

// ================================================================ 侧栏列表(UI 布局 v1)

namespace {

// 造一个"左列表 + 右列表"的侧栏配置。条目文案由测试注入 —— UI 层不认识这些词。
ui::SidebarConfig sidebar_cfg(std::size_t left_n, std::size_t right_n) {
  ui::SidebarConfig sb;
  sb.left_title = "models";
  sb.right_title = "play";
  sb.back_button_label = "back";
  for (std::size_t i = 0; i < left_n; ++i) sb.left_items.push_back("m" + std::to_string(i));
  for (std::size_t i = 0; i < right_n; ++i) sb.right_items.push_back("p" + std::to_string(i));
  return sb;
}

const ui::Control* find_kind(const ui::Hud& hud, ui::ControlKind k) {
  for (const auto& c : hud.controls()) {
    if (c.kind == k) return &c;
  }
  return nullptr;
}

}  // namespace

TEST(ui_Sidebar, BuildsTwoPanelsLeftAndRight) {
  ui::Hud hud;
  const ui::SidebarIds ids =
      ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sidebar_cfg(4, 6));

  const ui::Control* left = hud.find(ids.left_panel);
  const ui::Control* right = hud.find(ids.right_panel);
  ASSERT_NE(left, nullptr);
  ASSERT_NE(right, nullptr);
  EXPECT_EQ(left->kind, ui::ControlKind::Panel);
  EXPECT_EQ(right->kind, ui::ControlKind::Panel);

  // 左右分列:左面板整体在右面板左侧,两者不重叠,且中间留出 gap。
  // (不假设"越过屏宽中点" —— 两栏窄时面板可以都落在左半区,只要分列正确。)
  EXPECT_LT(left->rect_px.x, right->rect_px.x) << "左面板必须在右面板左侧";
  EXPECT_LE(left->rect_px.right(), right->rect_px.x) << "两块面板不许重叠";
  EXPECT_FLOAT_EQ(right->rect_px.x - left->rect_px.right(), test_hud_cfg().gap_dp)
      << "两栏之间必须留出 gap";
  EXPECT_FLOAT_EQ(left->rect_px.y, right->rect_px.y) << "两栏必须同高同顶";

  // 都必须在屏幕内(不越界)
  const float W = static_cast<float>(test_display().width);
  const float H = static_cast<float>(test_display().height);
  for (const auto* c : {left, right}) {
    EXPECT_GE(c->rect_px.x, 0.f);
    EXPECT_GE(c->rect_px.y, 0.f);
    EXPECT_LE(c->rect_px.right(), W + 0.5f);
    EXPECT_LE(c->rect_px.bottom(), H + 0.5f);
  }

  EXPECT_EQ(ids.left_items.size(), 4u);
  EXPECT_EQ(ids.right_items.size(), 6u);
  EXPECT_NE(ids.back_button, 0u);
}

TEST(ui_Sidebar, ItemsStackVerticallyInsideTheirPanel) {
  ui::Hud hud;
  const ui::SidebarIds ids =
      ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sidebar_cfg(4, 4));
  const ui::ListColumnLayout ll = hud.list_layout(ids.left_panel);
  const ui::ListColumnLayout rl = hud.list_layout(ids.right_panel);

  // 左列表:4 条都在可见区内,自上而下等距排列
  ASSERT_GE(ll.visible_rows, 4u);
  float prev_bottom = -1.f;
  for (std::size_t i = 0; i < ids.left_items.size(); ++i) {
    const ui::Control* it = hud.find(ids.left_items[i]);
    ASSERT_NE(it, nullptr);
    EXPECT_FLOAT_EQ(it->rect_px.h, ll.row_height_px);
    EXPECT_GE(it->rect_px.x, ll.viewport.x - 0.5f);
    EXPECT_LE(it->rect_px.right(), ll.viewport.right() + 0.5f);
    if (i == 0) {
      EXPECT_FLOAT_EQ(it->rect_px.y, ll.viewport.y);
    } else {
      EXPECT_GT(it->rect_px.y, prev_bottom - 0.5f) << "条目必须自上而下排";
    }
    prev_bottom = it->rect_px.bottom();
  }

  // 右列表条目必须落在**右面板**的 viewport 里(不是左面板)
  for (std::uint32_t id : ids.right_items) {
    const ui::Control* it = hud.find(id);
    ASSERT_NE(it, nullptr);
    EXPECT_GE(it->rect_px.x, rl.viewport.x - 0.5f);
    EXPECT_LE(it->rect_px.right(), rl.viewport.right() + 0.5f);
  }
}

TEST(ui_Sidebar, SelectionIsSingleAcrossList) {
  ui::Hud hud;
  ui::SidebarConfig sb = sidebar_cfg(5, 3);
  sb.left_selected = 2;
  const ui::SidebarIds ids = ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sb);

  int selected = 0;
  for (std::uint32_t id : ids.left_items) {
    const ui::Control* it = hud.find(id);
    ASSERT_NE(it, nullptr);
    if (it->selected) {
      ++selected;
      EXPECT_EQ(it->index, 2u) << "选中的必须是第 2 条";
    }
  }
  EXPECT_EQ(selected, 1) << "同一列表内至多一条选中";

  // 切换选中:旧的被清掉
  EXPECT_TRUE(hud.select_list_item(ids.left_panel, 4));
  EXPECT_FALSE(hud.find(ids.left_items[2])->selected);
  EXPECT_TRUE(hud.find(ids.left_items[4])->selected);
  // 越界下标 = 明确失败(不静默)
  EXPECT_FALSE(hud.select_list_item(ids.left_panel, 99));
  // 越界后所有条目都不该处于选中态(没有一条匹配)
  for (std::uint32_t id : ids.left_items) {
    EXPECT_FALSE(hud.find(id)->selected);
  }
}

TEST(ui_Sidebar, OverlongListScrollsWithoutDrawingOutside) {
  // 30 条塞进一个只能放 5~8 行的小面板:必须给出滚动提示、不越界绘制、不崩
  ui::Hud hud;
  ui::SidebarConfig sb = sidebar_cfg(2, 30);
  const ui::SidebarIds ids = ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sb);
  ui::ListColumnLayout lay = hud.list_layout(ids.right_panel);
  ASSERT_TRUE(lay.scrollable) << "条目数超过可见行时必须标记可滚动";
  ASSERT_GT(lay.visible_rows, 0u);
  EXPECT_LT(lay.visible_rows, 30u);

  // 可见条目数 = visible_rows,且每一条都在 viewport 内
  const auto visible = hud.visible_list_items(ids.right_panel);
  EXPECT_EQ(visible.size(), static_cast<std::size_t>(lay.visible_rows));
  for (std::uint32_t id : visible) {
    const ui::Control* it = hud.find(id);
    ASSERT_NE(it, nullptr);
    EXPECT_GE(it->rect_px.y, lay.viewport.y - 0.5f);
    EXPECT_LE(it->rect_px.bottom(), lay.viewport.bottom() + 0.5f);
  }

  // 滚到底:起始行被夹住,不会把列表滚出面板
  lay = hud.layout_list_panel(ids.right_panel, 999u, test_hud_cfg());
  EXPECT_EQ(lay.first_visible_row, 30u - lay.visible_rows)
      << "越界的滚动值必须夹到 last-visible 行";
  for (std::uint32_t id : hud.visible_list_items(ids.right_panel)) {
    const ui::Control* it = hud.find(id);
    EXPECT_LE(it->rect_px.bottom(), lay.viewport.bottom() + 0.5f);
  }

  // 滚动条几何必须夹在面板内
  EXPECT_TRUE(lay.has_scrollbar);
  EXPECT_GE(lay.scrollbar_track.x, lay.panel.x);
  EXPECT_LE(lay.scrollbar_track.right(), lay.panel.right() + 0.5f);
  EXPECT_LE(lay.scrollbar_track.bottom(), lay.panel.bottom() + 0.5f);
  EXPECT_LE(lay.scrollbar_thumb.bottom(), lay.scrollbar_track.bottom() + 0.5f);
}

TEST(ui_Sidebar, ScrollHintDisappearsWhenEverythingFits) {
  ui::Hud hud;
  const ui::SidebarIds ids =
      ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sidebar_cfg(3, 3));
  const ui::ListColumnLayout lay = hud.list_layout(ids.right_panel);
  EXPECT_FALSE(lay.scrollable) << "条目全部装得下时不该出现滚动提示";
  EXPECT_FALSE(lay.has_scrollbar);
}

TEST(ui_Sidebar, InvisibleItemsAreNotClickable) {
  // 滚出 viewport 的条目几何为 0 高 → 既不可见也不可命中
  ui::Hud hud;
  ui::SidebarConfig sb = sidebar_cfg(2, 30);
  const ui::SidebarIds ids = ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sb);
  hud.layout_list_panel(ids.right_panel, 0, test_hud_cfg());
  const auto visible = hud.visible_list_items(ids.right_panel);
  ASSERT_FALSE(visible.empty());

  // 找一个不可见条目,它的矩形必须为空
  for (std::uint32_t id : ids.right_items) {
    bool is_visible = false;
    for (std::uint32_t v : visible) {
      if (v == id) is_visible = true;
    }
    if (!is_visible) {
      const ui::Control* it = hud.find(id);
      EXPECT_TRUE(it->rect_px.empty()) << "不可见条目必须收成空矩形(否则会画到面板外)";
      break;
    }
  }
}

TEST(ui_Sidebar, EmptyListStillDrawsPanelAndDoesNotCrash) {
  ui::Hud hud;
  ui::SidebarConfig sb = sidebar_cfg(0, 0);
  const ui::SidebarIds ids = ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sb);
  EXPECT_NE(ids.left_panel, 0u) << "空列表也要有面板(否则 HUD 面板没画出来)";
  EXPECT_NE(ids.right_panel, 0u);
  EXPECT_TRUE(ids.left_items.empty());
  const ui::ListColumnLayout lay = hud.list_layout(ids.right_panel);
  EXPECT_EQ(lay.total_rows, 0u);
  EXPECT_FALSE(lay.scrollable);
  EXPECT_FALSE(hud.select_list_item(ids.right_panel, 0)) << "空列表没有可选项";

  mb::ui::detail::Overlay2D ov;
  ov.begin(ui::Rect{0, 0, 480, 320});
  hud.draw(ov);
  ov.end();
  EXPECT_GT(ov.primitive_count(), 0u) << "空列表也必须画出面板底色";
}

TEST(ui_Sidebar, ItemClickReportsListIndexNotControlId) {
  ui::Hud hud;
  ui::SidebarConfig sb = sidebar_cfg(3, 3);
  std::uint32_t left_hit = 999, right_hit = 999;
  sb.on_left_item = [&left_hit](std::uint32_t i) { left_hit = i; };
  sb.on_right_item = [&right_hit](std::uint32_t i) { right_hit = i; };
  const ui::SidebarIds ids = ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sb);

  const ui::Control* it = hud.find(ids.left_items[1]);
  ASSERT_NE(it, nullptr);
  const float cx = it->rect_px.x + it->rect_px.w * 0.5f;
  const float cy = it->rect_px.y + it->rect_px.h * 0.5f;
  EXPECT_TRUE(hud.on_input(pev(dev::InputEventKind::PointerDown, cx, cy)));
  EXPECT_TRUE(hud.on_input(pev(dev::InputEventKind::PointerUp, cx, cy)));
  EXPECT_EQ(left_hit, 1u) << "回调必须给列表内下标(不是控件 id)";

  const ui::Control* rit = hud.find(ids.right_items[2]);
  ASSERT_NE(rit, nullptr);
  const float rx = rit->rect_px.x + rit->rect_px.w * 0.5f;
  const float ry = rit->rect_px.y + rit->rect_px.h * 0.5f;
  hud.on_input(pev(dev::InputEventKind::PointerDown, rx, ry));
  hud.on_input(pev(dev::InputEventKind::PointerUp, rx, ry));
  EXPECT_EQ(right_hit, 2u);
}

TEST(ui_Input, SidebarPanelConsumesClickSoNoLeakToCamera) {
  // spec §7 ①:面板消费点击后**不得**漏给相机 —— 包括点中条目与点中面板空白处
  ui::Hud hud;
  ui::SidebarConfig sb = sidebar_cfg(4, 4);
  ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sb);

  ui::InputRouter r;
  RecordingTool tool;
  RecordingCamera cam;
  tool.active = true;  // 工具也激活,更容易暴露"漏给相机/工具"
  r.set_hud(&hud);
  r.set_tool(&tool);
  r.set_camera(&cam);

  const ui::SidebarIds ids = ui::build_sidebar_hud(
      &hud, test_hud_cfg(), test_display(), sidebar_cfg(4, 4));
  const ui::Control* item = hud.find(ids.right_items[1]);
  ASSERT_NE(item, nullptr);
  const float cx = item->rect_px.x + item->rect_px.w * 0.5f;
  const float cy = item->rect_px.y + item->rect_px.h * 0.5f;

  EXPECT_EQ(r.route(pev(dev::InputEventKind::PointerDown, cx, cy)), ui::InputOwner::Hud)
      << "点中列表面板条目必须归 HUD(spec §7 ①)";
  EXPECT_EQ(r.route(pev(dev::InputEventKind::PointerMove, cx + 3.f, cy + 2.f)),
            ui::InputOwner::Hud) << "Move 必须沿用按下时的归属";
  EXPECT_EQ(r.route(pev(dev::InputEventKind::PointerUp, cx, cy)), ui::InputOwner::Hud);
  EXPECT_EQ(cam.events, 0) << "面板消费后不得漏给相机";
  EXPECT_EQ(tool.events, 0) << "面板消费后不得漏给工具";

  // 面板空白处(没点到条目)同样必须由 Panel 消费
  const ui::ListColumnLayout lay = hud.list_layout(ids.left_panel);
  const float bx = lay.panel.x + 1.f;
  const float by = lay.panel.bottom() - 1.f;
  EXPECT_EQ(r.route(pev(dev::InputEventKind::PointerDown, bx, by)), ui::InputOwner::Hud);
  EXPECT_EQ(r.route(pev(dev::InputEventKind::PointerUp, bx, by)), ui::InputOwner::Hud);
  EXPECT_EQ(cam.events, 0);
  EXPECT_EQ(r.stats().dropped, 0u) << "面板内的事件不该有丢事件";
}

TEST(ui_Input, OverlongListScrollAreaAlsoConsumed) {
  // 滚动条所在的窄条也必须由 HUD 消费(它压在面板边缘,不能穿透到相机)
  ui::Hud hud;
  const ui::SidebarIds ids =
      ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sidebar_cfg(2, 30));
  ui::InputRouter r;
  RecordingCamera cam;
  r.set_hud(&hud);
  r.set_camera(&cam);
  const ui::Control* right = hud.find(ids.right_panel);
  ASSERT_NE(right, nullptr);
  const float sx = right->rect_px.right() - 3.f;
  const float sy = right->rect_px.y + right->rect_px.h * 0.5f;
  EXPECT_EQ(r.route(pev(dev::InputEventKind::PointerDown, sx, sy)), ui::InputOwner::Hud);
  EXPECT_EQ(cam.events, 0);
}

// ---- 路由:点右条目 → 经 Router 进空桩 → 返回按钮回列表 ----

TEST(ui_SidebarRoute, RightItemPushesStubAndBackReturns) {
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.display = test_display();
  cfg.mode = ui::TargetMode::Offscreen;
  cfg.scene_frame.mode = ui::TargetMode::Offscreen;
  ProbeFeature::State st;
  cfg.sidebar = sidebar_cfg(3, 4);
  // 右列表第 2 条 → 一个"空 FeatureHost"(只有骨架)
  ui::UiAppDeps deps;
  std::string err;
  ASSERT_TRUE(app.init(cfg, deps, &err)) << err;
  app.register_feature(ui::FeatureRegistration{
      ui::FeatureId("slot2"), [&st]() { return std::make_unique<ProbeFeature>(&st); }});
  ASSERT_TRUE(app.bind_sidebar_route(2, ui::FeatureId("slot2")));
  EXPECT_FALSE(app.bind_sidebar_route(99, ui::FeatureId("slot2")))
      << "越界下标必须明确失败";

  ASSERT_TRUE(app.router().current().empty()) << "初始在 HomeScreen";

  const auto ids = app.sidebar_ids();
  const ui::Control* item = app.hud().find(ids.right_items[2]);
  ASSERT_NE(item, nullptr);
  const float cx = item->rect_px.x + item->rect_px.w * 0.5f;
  const float cy = item->rect_px.y + item->rect_px.h * 0.5f;
  app.on_input(pev(dev::InputEventKind::PointerDown, cx, cy));
  app.on_input(pev(dev::InputEventKind::PointerUp, cx, cy));

  EXPECT_EQ(app.router().current().value, "slot2")
      << "点右侧条目必须经 Router 进入对应 FeatureHost(spec §4 唯一入口)";
  EXPECT_EQ(st.enters, 1);

  // 点返回 → 回列表(HomeScreen)
  const ui::Control* back = app.hud().find(app.sidebar_ids().back_button);
  ASSERT_NE(back, nullptr);
  const float bx = back->rect_px.x + back->rect_px.w * 0.5f;
  const float by = back->rect_px.y + back->rect_px.h * 0.5f;
  app.on_input(pev(dev::InputEventKind::PointerDown, bx, by));
  app.on_input(pev(dev::InputEventKind::PointerUp, bx, by));
  EXPECT_TRUE(app.router().current().empty()) << "返回按钮必须回列表";
  EXPECT_EQ(st.exits, 1);
}

TEST(ui_SidebarRoute, UnboundItemOnlyHighlights) {
  // 没绑路由的条目:点击不路由(不崩、不静默跳屏)
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.display = test_display();
  cfg.mode = ui::TargetMode::Offscreen;
  cfg.scene_frame.mode = ui::TargetMode::Offscreen;
  cfg.sidebar = sidebar_cfg(2, 3);
  ui::UiAppDeps deps;
  std::string err;
  ASSERT_TRUE(app.init(cfg, deps, &err)) << err;

  const auto ids = app.sidebar_ids();
  const ui::Control* item = app.hud().find(ids.right_items[0]);
  ASSERT_NE(item, nullptr);
  const float cx = item->rect_px.x + item->rect_px.w * 0.5f;
  const float cy = item->rect_px.y + item->rect_px.h * 0.5f;
  app.on_input(pev(dev::InputEventKind::PointerDown, cx, cy));
  app.on_input(pev(dev::InputEventKind::PointerUp, cx, cy));
  EXPECT_TRUE(app.router().current().empty()) << "未绑路由的条目不该跳转";
}

TEST(ui_SidebarRoute, SurfaceChangedRebuildsSidebarWithoutLosingRoutes) {
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.display = test_display();
  cfg.mode = ui::TargetMode::Offscreen;
  cfg.scene_frame.mode = ui::TargetMode::Offscreen;
  cfg.sidebar = sidebar_cfg(2, 3);
  ProbeFeature::State st;
  ui::UiAppDeps deps;
  std::string err;
  ASSERT_TRUE(app.init(cfg, deps, &err)) << err;
  app.register_feature(ui::FeatureRegistration{
      ui::FeatureId("slot1"), [&st]() { return std::make_unique<ProbeFeature>(&st); }});
  ASSERT_TRUE(app.bind_sidebar_route(1, ui::FeatureId("slot1")));

  // 竖屏旋转:侧栏必须按新尺寸重排,且所有控件仍在新屏幕内
  dev::AppLifecycleEvent rot;
  rot.kind = dev::LifecycleKind::SurfaceChanged;
  rot.width = 320;
  rot.height = 480;
  app.on_lifecycle(rot);

  bool saw_item = false;
  for (const auto& c : app.hud().controls()) {
    EXPECT_LE(c.rect_px.right(), 320.f + 0.5f) << "控件越界: " << c.label;
    EXPECT_LE(c.rect_px.bottom(), 480.f + 0.5f) << "控件越界: " << c.label;
    if (c.kind == ui::ControlKind::ListItem) saw_item = true;
  }
  EXPECT_TRUE(saw_item) << "旋转后列表条目必须还在";

  // 路由绑定必须保留:点第 1 条仍然能进空桩
  const ui::Control* item = app.hud().find(app.sidebar_ids().right_items[1]);
  ASSERT_NE(item, nullptr);
  ASSERT_FALSE(item->rect_px.empty());
  const float cx = item->rect_px.x + item->rect_px.w * 0.5f;
  const float cy = item->rect_px.y + item->rect_px.h * 0.5f;
  app.on_input(pev(dev::InputEventKind::PointerDown, cx, cy));
  app.on_input(pev(dev::InputEventKind::PointerUp, cx, cy));
  EXPECT_EQ(app.router().current().value, "slot1") << "旋转后路由绑定不得丢失";
}

TEST(ui_Sidebar, DrawIsDeterministicAndStaysInBounds) {
  // 绘制顺序固定 + 所有图元都夹在屏幕内(不越界绘制)
  ui::Hud hud;
  ui::build_sidebar_hud(&hud, test_hud_cfg(), test_display(), sidebar_cfg(4, 30));
  mb::ui::detail::Overlay2D a, b;
  a.begin(ui::Rect{0, 0, 480, 320});
  hud.draw(a);
  a.end();
  b.begin(ui::Rect{0, 0, 480, 320});
  hud.draw(b);
  b.end();
  ASSERT_EQ(a.primitives().size(), b.primitives().size());
  EXPECT_GT(a.primitives().size(), 0u);
  for (std::size_t i = 0; i < a.primitives().size(); ++i) {
    const auto& pa = a.primitives()[i];
    const auto& pb = b.primitives()[i];
    EXPECT_EQ(pa.kind, pb.kind);
    EXPECT_EQ(pa.color, pb.color);
    EXPECT_FLOAT_EQ(pa.a.x, pb.a.x);
    EXPECT_FLOAT_EQ(pa.b.y, pb.b.y);
    EXPECT_GE(pa.a.x, 0.f);
    EXPECT_GE(pa.a.y, 0.f);
    EXPECT_LE(pa.b.x, 480.f + 0.5f);
    EXPECT_LE(pa.b.y, 320.f + 0.5f);
  }
}

// ================================================================ Perf(spec §6)

TEST(ui_Perf, SingleSubmitAndZeroAllocAreEnforced) {
  ui::GovConfig cfg;
  cfg.frame_budget_ms = 16.6f;
  ui::PerfGovernor gov(cfg);

  ui::FrameSample good{};
  good.submit_count = 1;
  good.vma_alloc_count = 0;
  good.buckets.scene_ms = 4.f;
  good.buckets.ui_ms = 1.f;
  EXPECT_TRUE(gov.report_frame(good));
  EXPECT_EQ(gov.stats().submit_violations, 0u);

  // 每帧 2 次 submit = 违规(spec §5.4「UI 单独一次 submit」禁止)
  ui::FrameSample two_submits = good;
  two_submits.submit_count = 2;
  EXPECT_FALSE(gov.report_frame(two_submits));
  EXPECT_EQ(gov.stats().submit_violations, 1u);

  // 稳态帧出现 VMA 分配 = 违规(spec §6 G5 / SDK M5)
  ui::FrameSample alloc = good;
  alloc.vma_alloc_count = 3;
  EXPECT_FALSE(gov.report_frame(alloc));
  EXPECT_EQ(gov.stats().vma_alloc_violations, 1u);
}

TEST(ui_Perf, DegradesByExplicitTierWithHysteresis) {
  ui::GovConfig cfg;
  cfg.frame_budget_ms = 16.6f;
  cfg.degrade_after_frames = 3;
  cfg.recover_after_frames = 5;
  cfg.recover_margin_ratio = 0.5f;
  ui::PerfGovernor gov(cfg);
  EXPECT_EQ(gov.tier(), ui::QualityTier::Full);

  ui::FrameSample slow{};
  slow.submit_count = 1;
  slow.buckets.scene_ms = 30.f;  // 超预算
  for (int i = 0; i < 2; ++i) gov.report_frame(slow);
  EXPECT_EQ(gov.tier(), ui::QualityTier::Full) << "未达连续帧数阈值不降档(防抖)";
  gov.report_frame(slow);
  EXPECT_EQ(gov.tier(), ui::QualityTier::NoMsaa) << "连续超预算必须降一档(L1)";
  EXPECT_FALSE(gov.ui_msaa_enabled()) << "L1:关 MSAA";
  ASSERT_EQ(gov.tier_changes().size(), 1u);
  EXPECT_TRUE(gov.tier_changes()[0].reason.find("over") != std::string::npos)
      << "档位切换必须带原因,不静默(spec §6 G2)";

  // 继续超预算 → 逐档下降
  for (int i = 0; i < 3; ++i) gov.report_frame(slow);
  EXPECT_EQ(gov.tier(), ui::QualityTier::SimpleUi);
  EXPECT_TRUE(gov.ui_simplified());
  for (int i = 0; i < 3; ++i) gov.report_frame(slow);
  EXPECT_EQ(gov.tier(), ui::QualityTier::LowRes);
  EXPECT_LT(gov.render_scale(), 1.f) << "L3 降低分辨率(spec §6 G2,仅离屏可做)";
  for (int i = 0; i < 10; ++i) gov.report_frame(slow);
  EXPECT_EQ(gov.tier(), ui::QualityTier::LowRes) << "L3 是底,不再降";

  // 恢复需要连续低负载帧(迟滞)
  ui::FrameSample fast{};
  fast.submit_count = 1;
  fast.buckets.scene_ms = 1.f;
  for (int i = 0; i < 4; ++i) gov.report_frame(fast);
  EXPECT_EQ(gov.tier(), ui::QualityTier::LowRes) << "恢复帧数不足不得升档";
  gov.report_frame(fast);
  EXPECT_EQ(gov.tier(), ui::QualityTier::SimpleUi) << "连续低负载必须升一档";
}

TEST(ui_Perf, UiDrawCallAndVertexCapsAreChecked) {
  ui::GovConfig cfg;
  cfg.ui_max_draw_calls = 50;
  cfg.ui_max_vertices = 8000;
  ui::PerfGovernor gov(cfg);
  ui::FrameSample s{};
  s.submit_count = 1;
  s.draw_calls = 51;
  s.vertices = 8001;
  EXPECT_FALSE(gov.report_frame(s));
  EXPECT_EQ(gov.stats().ui_drawcall_violations, 1u);
  EXPECT_EQ(gov.stats().ui_vertex_violations, 1u);
}

TEST(ui_Perf, InputLatencyTargetIsEnforced) {
  ui::GovConfig cfg;
  cfg.max_input_latency_frames = 2;
  ui::PerfGovernor gov(cfg);
  ui::FrameSample s{};
  s.submit_count = 1;
  s.input_latency_frames = 2;
  EXPECT_TRUE(gov.report_frame(s));
  s.input_latency_frames = 3;
  EXPECT_FALSE(gov.report_frame(s));
  EXPECT_EQ(gov.stats().latency_violations, 1u);
}

TEST(ui_Perf, PanelTextIsStableAscii) {
  ui::PerfGovernor gov;
  ui::FrameSample s{};
  s.submit_count = 1;
  gov.report_frame(s);
  const std::string text = gov.format_panel();
  EXPECT_FALSE(text.empty());
  EXPECT_NE(text.find("tier="), std::string::npos);
  EXPECT_NE(text.find("submit_viol="), std::string::npos);
}

// ================================================================ SceneFrame(调研 v2 §7 新路线)
//
// 路线变更:旧 Presenter 把「场景 pass + UI pass」录进同一 command list 再上屏,
// 该路线作废。新 `SceneFrameDriver` 只把**场景**交给壳层的 `ISceneFrameSink`,
// UI 合成归壳层。下面这些用例验证驱动侧那部分不变量:
// 每帧恰一次 submit、阶段顺序、失败不重试、后台不消耗帧号、输入延迟可测。

TEST(ui_SceneFrame, OneFrameOneSubmitOnePresent) {
  FakeSink sink;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);

  const auto r = d.run_frame();
  EXPECT_EQ(r.status, ui::FrameStatus::Ok);
  EXPECT_EQ(r.phase, ui::FramePhase::Presented);
  EXPECT_EQ(r.submits_this_frame, 1u) << "spec 10 验收门 2:每帧恰一次 submit";
  EXPECT_EQ(sink.acquires, 1);
  EXPECT_EQ(sink.presents, 1);
}

TEST(ui_SceneFrame, RunsSixtyFramesWithoutDebt) {
  FakeSink sink;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);
  for (int i = 0; i < 60; ++i) {
    const auto r = d.run_frame();
    ASSERT_EQ(r.status, ui::FrameStatus::Ok) << "第 " << i << " 帧失败";
    ASSERT_EQ(r.submits_this_frame, 1u) << "第 " << i << " 帧 submit 数不为 1";
    EXPECT_LE(d.frames_in_flight(), 2u) << "spec 5.1 P5:帧栅栏最多滞后 N=2 帧";
  }
  EXPECT_EQ(sink.acquires, 60);
  EXPECT_EQ(sink.presents, 60);
}

TEST(ui_SceneFrame, InactiveSkipsWithoutConsumingFrame) {
  FakeSink sink;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);
  d.set_active(false);  // G7:后台
  const auto r = d.run_frame();
  EXPECT_EQ(r.status, ui::FrameStatus::NoSurface);
  EXPECT_EQ(r.phase, ui::FramePhase::Skipped);
  EXPECT_EQ(sink.acquires, 0) << "后台不得 acquire";
  EXPECT_EQ(d.frames_in_flight(), 0u) << "后台不得推进帧栅栏";

  d.set_active(true);
  const auto r2 = d.run_frame();
  EXPECT_EQ(r2.status, ui::FrameStatus::Ok);
  EXPECT_EQ(r2.frame_index, 0u) << "后台期间不消耗帧号";
}

TEST(ui_SceneFrame, AcquireFailureIsReportedNotRetried) {
  FakeSink sink;
  sink.fail_acquire = true;
  sink.status = ui::SinkStatus::NeedRebuild;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);
  const auto r = d.run_frame();
  EXPECT_EQ(r.status, ui::FrameStatus::NeedRebuild) << "OUT_OF_DATE 必须映射成 NeedRebuild";
  EXPECT_EQ(sink.acquires, 1) << "失败后不得内部重试(重试混淆问题归属)";
  EXPECT_EQ(sink.submits, 0);
}

TEST(ui_SceneFrame, FailureStopsBeforeSubmitAndPresent) {
  // 新路线没有 WaitFence 阶段(GPU 同步归壳层),失败必须停在出问题的阶段上。
  FakeSink sink;
  sink.fail_acquire = true;
  sink.status = ui::SinkStatus::SurfaceLost;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);
  const auto r = d.run_frame();
  EXPECT_EQ(r.status, ui::FrameStatus::SurfaceLost);
  EXPECT_EQ(r.phase, ui::FramePhase::Skipped);
  EXPECT_EQ(sink.submits, 0);
  EXPECT_EQ(sink.presents, 0);

  // 成功路径:阶段停在 Presented
  FakeSink ok;
  ui::SceneFrameDriver d2;
  FakeCommandList cmds_d2;
  d2.set_command_list(&cmds_d2);
  d2.set_sink(&ok);
  const auto r2 = d2.run_frame();
  EXPECT_EQ(r2.phase, ui::FramePhase::Presented);
  EXPECT_EQ(ok.acquires, 1);
  EXPECT_EQ(ok.presents, 1);
}

TEST(ui_SceneFrame, InputLatencyTracked) {
  FakeSink sink;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);
  d.mark_input(0);  // 第 0 帧时登记输入
  const auto r0 = d.run_frame();
  EXPECT_EQ(r0.input_latency_frames, 0u);
  const auto r1 = d.run_frame();
  EXPECT_EQ(r1.input_latency_frames, 1u) << "spec 6 G6:input->present 帧差";
  EXPECT_LE(r1.input_latency_frames, 2u);
}

TEST(ui_SceneFrame, SubmitFailureSurfaces) {
  FakeSink sink;
  sink.fail_submit = true;
  sink.status = ui::SinkStatus::SubmitFailed;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);
  const auto r = d.run_frame();
  EXPECT_EQ(r.status, ui::FrameStatus::SubmitFailed);
  EXPECT_EQ(sink.presents, 0) << "提交失败不得继续 present";
}

TEST(ui_SceneFrame, PresentFailureSurfaces) {
  FakeSink sink;
  sink.fail_present = true;
  sink.status = ui::SinkStatus::SurfaceLost;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);
  const auto r = d.run_frame();
  EXPECT_EQ(r.status, ui::FrameStatus::SurfaceLost);
}

TEST(ui_SceneFrame, NoSinkSkips) {
  // 离屏模式(CLI/CI):没有壳层 surface,场景帧跳过是**正常**的,不是错误
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  const auto r = d.run_frame();
  EXPECT_EQ(r.status, ui::FrameStatus::NoSurface);
  EXPECT_TRUE(r.ok()) << "跳过不是失败";
  EXPECT_EQ(r.phase, ui::FramePhase::Skipped);
}

TEST(ui_SceneFrame, LifecyclePauseAndResume) {
  FakeSink sink;
  ui::SceneFrameDriver d;
  FakeCommandList cmds_d;
  d.set_command_list(&cmds_d);
  d.set_sink(&sink);

  dev::AppLifecycleEvent ev{};
  ev.kind = dev::LifecycleKind::Paused;
  d.on_lifecycle(ev);
  EXPECT_FALSE(d.active());
  EXPECT_EQ(d.run_frame().status, ui::FrameStatus::NoSurface);

  ev.kind = dev::LifecycleKind::Resumed;
  d.on_lifecycle(ev);
  EXPECT_TRUE(d.active());
  EXPECT_EQ(d.run_frame().status, ui::FrameStatus::Ok);
}

// 命令 12 的契约(command.h 第 138 行):bind_sampled_texture **计入 command_count()**,
// 与 bind_pipeline 同口径。这条容易漏 —— 漏了的话回放比对"命令条数一致"时
// 会把纹理绑定算漏,画面只是"没纹理",**不报错**。
TEST(ui_SceneFrame, BindSampledTextureCountsAsCommand) {
  FakeCommandList cmds;
  EXPECT_EQ(cmds.command_count(), 0u);

  mb::resources::ResourceId tex;
  tex.id = 11;
  mb::resources::ResourceId smp;
  smp.id = 22;
  ASSERT_TRUE(cmds.bind_sampled_texture(tex, smp, 3u).ok());

  EXPECT_EQ(cmds.command_count(), 1u) << "bind_sampled_texture 必须计入 command_count()";
  ASSERT_EQ(cmds.sampled_binds.size(), 1u);
  EXPECT_EQ(cmds.sampled_binds[0].slot, 3u);
  EXPECT_EQ(cmds.sampled_binds[0].texture.id, tex.id);
  EXPECT_EQ(cmds.sampled_binds[0].sampler.id, smp.id);
}

// ================================================================ UiApp 装配

TEST(ui_UiApp, InitFailsExplicitlyWithoutSink) {
  // 主路径缺件必须明确失败,不能静默退化成离屏(spec §3 方案 A 禁止)
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.mode = ui::TargetMode::Swapchain;
  ui::UiAppDeps deps;
  deps.scene_sink = nullptr;
  std::string err;
  EXPECT_FALSE(app.init(cfg, deps, &err));
  EXPECT_FALSE(err.empty()) << "失败必须带原因";
}

TEST(ui_UiApp, OffscreenModeRunsFrames) {
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.display = test_display();
  cfg.mode = ui::TargetMode::Offscreen;
  cfg.scene_frame.mode = ui::TargetMode::Offscreen;
  ui::UiAppDeps deps;
  std::string err;
  ASSERT_TRUE(app.init(cfg, deps, &err)) << err;

  for (int i = 0; i < 5; ++i) {
    const auto r = app.run_frame(0.f, 0.f);
    // 离屏模式没有壳层 surface:场景帧按 G7 跳过,不是错误。
    EXPECT_EQ(r.status, ui::FrameStatus::NoSurface);
    EXPECT_TRUE(r.ok());
    EXPECT_EQ(r.submits_this_frame, 0u) << "没有 sink 就没有场景提交";
  }
  EXPECT_EQ(app.governor().stats().submit_violations, 0u);
  EXPECT_EQ(ui::as_internal(&app)->overlay().primitive_count() > 0, true) << "HUD 必须产出图元";
  EXPECT_FALSE(app.debug_panel().empty());
}

TEST(ui_UiApp, HudBackButtonRoutesThroughRouter) {
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.display = test_display();
  cfg.mode = ui::TargetMode::Offscreen;
  cfg.scene_frame.mode = ui::TargetMode::Offscreen;
  ui::UiAppDeps deps;
  std::string err;
  ASSERT_TRUE(app.init(cfg, deps, &err)) << err;

  ProbeFeature::State st;
  app.register_feature(ui::FeatureRegistration{ui::FeatureId("probe"),
                                              [&st]() { return std::make_unique<ProbeFeature>(&st); }});
  ASSERT_EQ(app.router().push(ui::FeatureId("probe")), ui::RouteAction::Pushed);

  // 把回退按钮接到 Router 的 callback 上(HUD 只依赖函数对象,不依赖 Router)
  auto cb = app.router().callback();
  std::uint32_t back_id = 0;
  for (const auto& c : app.hud().controls()) {
    if (c.kind == ui::ControlKind::Button && c.label == "back") back_id = c.id;
  }
  ASSERT_NE(back_id, 0u);
  app.hud().find(back_id)->on_click = [cb]() { cb(ui::FeatureId{}); };

  const ui::Control* back = app.hud().find(back_id);
  const float cx = back->rect_px.x + back->rect_px.w * 0.5f;
  const float cy = back->rect_px.y + back->rect_px.h * 0.5f;
  app.on_input(pev(dev::InputEventKind::PointerDown, cx, cy));
  app.on_input(pev(dev::InputEventKind::PointerUp, cx, cy));

  EXPECT_TRUE(app.router().current().empty()) << "HUD 回退按钮必须经 Router 回 HomeScreen";
  EXPECT_EQ(st.exits, 1);
}

TEST(ui_UiApp, PauseStopsPresentResumeRestores) {
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.display = test_display();
  // 有壳层 sink 才能验证"暂停 → 不提交、恢复 → 继续提交"这条 G7 语义。
  cfg.mode = ui::TargetMode::Swapchain;
  FakeSink sink;
  FakeCommandList cmds;
  ui::UiAppDeps deps;
  deps.scene_sink = &sink;
  deps.scene_command_list = &cmds;
  std::string err;
  ASSERT_TRUE(app.init(cfg, deps, &err)) << err;

  ASSERT_EQ(app.run_frame(0.f, 0.f).status, ui::FrameStatus::Ok);
  const int submits_before = sink.submits;
  const int presents_before = sink.presents;
  EXPECT_EQ(submits_before, 1) << "前台帧必须提交一次";

  dev::AppLifecycleEvent paused;
  paused.kind = dev::LifecycleKind::Paused;
  app.on_lifecycle(paused);
  const auto r = app.run_frame(0.f, 0.f);
  EXPECT_EQ(r.status, ui::FrameStatus::NoSurface) << "G7:切后台必须暂停 present";
  EXPECT_EQ(sink.submits, submits_before) << "后台不得提交";
  EXPECT_EQ(sink.presents, presents_before) << "后台不得 present";
  EXPECT_EQ(sink.acquires, 1) << "后台不得 acquire";

  dev::AppLifecycleEvent resumed;
  resumed.kind = dev::LifecycleKind::Resumed;
  app.on_lifecycle(resumed);
  EXPECT_EQ(app.run_frame(0.f, 0.f).status, ui::FrameStatus::Ok);
  EXPECT_EQ(sink.submits, submits_before + 1) << "恢复后要继续提交";
}

TEST(ui_UiApp, SurfaceChangedRelayoutsHud) {
  ui::UiApp app;
  ui::UiAppConfig cfg;
  cfg.display = test_display();
  cfg.mode = ui::TargetMode::Offscreen;
  cfg.scene_frame.mode = ui::TargetMode::Offscreen;
  ui::UiAppDeps deps;
  std::string err;
  ASSERT_TRUE(app.init(cfg, deps, &err)) << err;

  dev::AppLifecycleEvent rot;
  rot.kind = dev::LifecycleKind::SurfaceChanged;
  rot.width = 320;
  rot.height = 480;
  app.on_lifecycle(rot);
  // 旋转后所有控件仍必须在新的屏幕内(布局真的重算了)
  for (const auto& c : app.hud().controls()) {
    EXPECT_LE(c.rect_px.right(), 320.f + 0.5f) << "控件越界: " << c.label;
  }
}

// ================================================================ 离屏 / golden(spec §5.5、§10 门 5)

namespace {

struct SwEnv {
  std::unique_ptr<dev::IRenderDevice> device;
  std::unique_ptr<dev::IRenderTarget> target;
  std::unique_ptr<mb::backend::VulkanFrameRenderer> renderer;
  std::unique_ptr<ui::OffscreenTargetRenderer> host;
  std::unique_ptr<ui::UiApp> app;
  std::unique_ptr<ui::MemoryStateStore> store;

  bool build(ui::u32 w, ui::u32 h, const std::string& feature_id) {
    auto r = dev::create_render_device([] {
      dev::DeviceDesc d;
      d.app_name = "MagicBlocks UI Test";
      d.require_software_rasterizer = true;
      return d;
    }());
    if (!r.ok()) {
      ADD_FAILURE() << "创建设备失败: " << r.message();
      return false;
    }
    device = r.take();
    if (device->caps().device_name.find("SwiftShader") == std::string::npos &&
        device->caps().device_name.find("llvmpipe") == std::string::npos &&
        device->caps().device_name.find("lavapipe") == std::string::npos) {
      ADD_FAILURE() << "要求软件光栅设备,实际 " << device->caps().device_name;
      return false;
    }

    dev::TargetDesc td;
    td.kind = dev::TargetDesc::Kind::Offscreen;
    td.extent = {w, h};
    td.with_depth = false;
    auto t = device->create_offscreen_target(td);
    if (!t.ok()) {
      ADD_FAILURE() << "创建离屏目标失败: " << t.message();
      return false;
    }
    target = t.take();
    auto* off = dynamic_cast<mb::backend::OffscreenTarget*>(target.get());
    if (!off) {
      ADD_FAILURE() << "离屏目标类型不符";
      return false;
    }
    auto* vkdev = dynamic_cast<mb::backend::VulkanRenderDevice*>(device.get());
    if (!vkdev) {
      ADD_FAILURE() << "设备类型不符";
      return false;
    }
    renderer = std::make_unique<mb::backend::VulkanFrameRenderer>(vkdev->context(), off);
    host = std::make_unique<ui::OffscreenTargetRenderer>();
    if (!host->attach(renderer.get())) {
      ADD_FAILURE() << "离屏后端 attach 失败";
      return false;
    }

    ui::UiAppConfig cfg;
    cfg.display = ui::DisplayInfo{w, h, 1.f};
    cfg.mode = ui::TargetMode::Offscreen;
    cfg.scene_frame.mode = ui::TargetMode::Offscreen;
    // 与 magicblocks-ui-cli 用**同一套** HUD 布局参数(CLI 侧也钉住了这套):
    // golden 由 CLI 生成、由本测试比对,两边几何必须一致,否则永远对不上。
    cfg.hud = test_hud_cfg();
    // 侧栏条目必须与 magicblocks-ui-cli 的 default_sidebar() **完全相同**:
    // UI 层不内置任何条目(spec §2),条目纯属"外部注入",所以 golden 的
    // 生成方(CLI)与比对方(本测试)必须注入同一份数据。
    cfg.sidebar.left_title = "models";
    cfg.sidebar.right_title = "play";
    cfg.sidebar.back_button_label = "back";
    cfg.sidebar.left_items = {"cube", "quad", "sphere", "cylinder"};
    cfg.sidebar.right_items = {"slot0", "slot1", "slot2", "slot3",
                               "slot4", "slot5", "slot6", "slot7"};
    ui::UiAppDeps deps;
    // 离屏模式没有壳层 surface:场景帧走 G7 跳过,UI 图元由离屏通道单独出图。
    deps.scene_sink = nullptr;
    store = std::make_unique<ui::MemoryStateStore>();
    deps.state_store = store.get();

    app = std::make_unique<ui::UiApp>();
    std::string err;
    if (!app->init(cfg, deps, &err)) {
      ADD_FAILURE() << "UI 初始化失败: " << err;
      return false;
    }
    if (!feature_id.empty()) {
      app->register_feature(ui::FeatureRegistration{ui::FeatureId(feature_id),
                                                   []() { return std::make_unique<ProbeFeature>(nullptr); }});
      if (app->router().push(ui::FeatureId(feature_id)) != ui::RouteAction::Pushed) {
        ADD_FAILURE() << "进入玩法失败";
        return false;
      }
    }
    return true;
  }

  bool render(mb::ImageRgba8* img) {
    img->width = target->extent().width;
    img->height = target->extent().height;
    img->pixels.assign(img->byte_size(), 0);
    app->run_frame(0.f, 0.f);
    if (!host->present(*app, img->width, img->height, img->pixels.data(), img->width * 4u)) {
      ADD_FAILURE() << "离屏渲染失败";
      return false;
    }
    return true;
  }
};

}  // namespace

TEST(ui_Offscreen, RendersDeterministicFrame) {
  SwEnv env;
  ASSERT_TRUE(env.build(320, 240, ""));
  mb::ImageRgba8 a, b;
  ASSERT_TRUE(env.render(&a));
  ASSERT_TRUE(env.render(&b));
  ASSERT_EQ(a.pixels.size(), b.pixels.size());
  EXPECT_EQ(std::memcmp(a.pixels.data(), b.pixels.data(), a.pixels.size()), 0)
      << "离屏出图必须逐像素可复现(golden 的前提)";
  // 画面不能是纯黑(说明 UI 真的画上去了)
  std::size_t nonbg = 0;
  for (std::size_t i = 0; i < a.pixels.size(); i += 4) {
    if (a.pixels[i] > 40 || a.pixels[i + 1] > 40 || a.pixels[i + 2] > 40) ++nonbg;
  }
  EXPECT_GT(nonbg, 500u) << "UI 图元没有画到离屏图上";
}

TEST(ui_Offscreen, MatchesGolden) {
  SwEnv env;
  ASSERT_TRUE(env.build(320, 240, ""));
  mb::ImageRgba8 img;
  ASSERT_TRUE(env.render(&img));

  const std::string dir = MB_GOLDEN_DIR;
  mb::ImageRgba8 golden;
  std::string err;
  ASSERT_TRUE(mb::read_png_rgba8(dir + "/golden_ui.png", &golden, &err))
      << "读取 golden 失败: " << err << "\n(先跑 magicblocks-ui-cli render 生成基线)";
  ASSERT_EQ(golden.width, img.width);
  ASSERT_EQ(golden.height, img.height);

  const std::size_t diff = mb::count_differing_pixels(golden, img, 8);
  const std::size_t total = static_cast<std::size_t>(img.width) * img.height;
  EXPECT_EQ(diff, 0u) << "与 golden 差异像素 " << diff << "/" << total;
}

TEST(ui_Offscreen, OffscreenPathIsTheOnlyReader) {
  // spec 10 门 1 的运行时旁证:场景驱动根本不持有读回入口。
  // 离屏模式没有壳层 surface,场景帧按 G7 跳过,像素完全由离屏通道产出。
  SwEnv env;
  ASSERT_TRUE(env.build(160, 120, ""));
  mb::ImageRgba8 img;
  ASSERT_TRUE(env.render(&img));
  const auto& frames = env.app->scene_frame().history();
  ASSERT_FALSE(frames.empty()) << "每帧都要记账";
  for (const auto& f : frames) {
    EXPECT_EQ(f.status, ui::FrameStatus::NoSurface) << "离屏模式不应尝试上屏";
    EXPECT_EQ(f.submits_this_frame, 0u) << "没有 sink 就没有场景提交";
  }
}
