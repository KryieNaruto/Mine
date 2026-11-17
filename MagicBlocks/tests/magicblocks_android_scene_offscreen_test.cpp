// MagicBlocks —— D9「立方体渲染成一整块黄褐色实心方块」的**数值取证**
//
// ============================================================================
// 这份用例要回答的是：那一块黄褐色，是**哪一条公式**算出来的
// ============================================================================
//
// pad 截图上的缺陷长这样：屏幕上只有一个均匀的黄褐色块，六面不分、明暗不分。
// 这个形态**同时**兼容至少四种成因，而它们在截图上完全一样：
//
//   A. albedo（材质基色）被某个偏黄的颜色钉死了 —— 六个面标签色里 +Z/-Z 都是黄褐系；
//   B. 环境项是"常量"—— 辐照度表对任何方向都返回同一个值，于是漫反射与法线无关；
//   C. 方向光几乎纯顶光，暗面之暗面之间没有任何梯度；
//   D. 取景只看得见**一个**面 —— 一个面 + 均匀光照 = 数学上必然的一整块纯色。
//
// 定位结论是 **D 为主、A/B/C 为辅**（完整成因链见 docs/t52-P2-d9-flat-block.md）。
// 下面四组用例把 D、B、C、A 逐条钉住，第 5 组钉顶点流契约（几何塌陷那种可能）。
//
// ============================================================================
// 为什么不渲一张离屏 PNG 来量
// ============================================================================
//
// 试过，并且**验证了边界**：SceneRenderer 的离屏路径复用的是上屏录制与提交
// （record_into → submit_command_list），而提交侧要求目标带 present 布局
// （交换链图才能转 PRESENT_SRC_KHR）。引擎的离屏目标是普通 RGBA8 图，混进
// 那条通道会直接在 submit_device_frame 里崩（0xC0000005），不是"能渲但颜色
// 不对"那种可绕过的失败。要出离屏 PNG 得给后端加一条 from_swapchain=false 的
// 独立提交通道 —— 那是渲染架构改动，不属于 D9 的修复范围。
//
// 所以这里量的是**与目标无关的那部分**：相机/取景、IBL 表、光照方向、
// 顶点色、材质→GPU 的搬运、顶点流契约。这几样里任何一样错，画面必然是平的。
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "android/scene_renderer.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/ibl.h"
#include "magicblocks/primitives/material.h"
#include "magicblocks/primitives/material_presets.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"
#include "magicblocks_shader_reflection.h"

namespace mbp = magicblocks::primitives;
namespace res = magicblocks::resources;
namespace reflect = magicblocks::resources::reflect;
namespace prim = magicblocks::primitives;
namespace mba = magicblocks::android;

namespace {

// pbr.slang 里方向光的常量（shader 源码字面量）：
//   pbrSceneFSkLightDir = normalize(float3(0.45, 0.85, 0.30))
// 这里重抄一遍是为了让"方向光朝哪"成为一个**可断言的数**，而不是注释里的一句话。
constexpr double kLightDirX = 0.45;
constexpr double kLightDirY = 0.85;
constexpr double kLightDirZ = 0.30;

// 立方体六个面法线，面序与 resources::CubeFace 一致（+X,-X,+Y,-Y,+Z,-Z）。
struct Dir {
  double x = 0.0, y = 0.0, z = 0.0;
};

Dir face_dir(int face) {
  switch (face) {
    case 0: return {1, 0, 0};
    case 1: return {-1, 0, 0};
    case 2: return {0, 1, 0};
    case 3: return {0, -1, 0};
    case 4: return {0, 0, 1};
    default: return {0, 0, -1};
  }
}

const char* face_name(int face) {
  static const char* kNames[6] = {"+X", "-X", "+Y", "-Y", "+Z", "-Z"};
  return kNames[face];
}

double dot(Dir a, Dir b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// 用**生产的那一份** view-proj 把世界点送到 NDC。
//
// 为什么不自己乘一遍旋转：camera_view_proj 里 build 的是
// `make_look_at(eye = dist*back, target = 0, up = R列1)`，相机基在世界里的
// 朝向是 `-back`。任何"把法线乘 Ry(yaw)*Rx(pitch) 再读 z"的重推都会差一个
// 符号，而那个符号恰好把"可见面"算成它的反面 —— 测试于是会为看不见的那一侧
// 写满断言还全绿。这类"测试自己算错、然后证明了错的东西"正是本项目踩过的坑。
struct NdcPoint {
  double x = 0.0, y = 0.0;
  bool in_front = false;
};

NdcPoint to_ndc(const prim::Mat4& view_proj, Dir world) {
  const prim::Vec4 c = view_proj * prim::Vec4{float(world.x), float(world.y), float(world.z), 1.0f};
  NdcPoint p{};
  if (c.w <= 1e-6f) return p;  // 在相机平面之后
  p.in_front = true;
  p.x = double(c.x) / double(c.w);
  p.y = double(c.y) / double(c.w);
  return p;
}

// 相机在世界里的位置（眼睛）。
//
// 为什么需要它：判断"这个面朝向相机吗"要靠**背面剔除**，而归属判据是
// 法线 · (eye - 面心) > 0 —— 必须知道 eye 在哪。
//
// 为什么不去重抄 camera_view_proj 的 eye 公式：那等于把相机又实现一遍，
// 两份一旦漂移，"哪些面可见"的结论会静默失准。这里改为**从生产矩阵反解**：
// view 的 3x3 是正交阵 R（世界→相机），平移列是 -R·eye，所以
//     R^T · (col3) = R^T·(-R·eye) = -eye   ⇒   eye = -(R^T · col3)
// Col3 需要先做透视除法（P 给第 4 列乘的是 1，给前 3 列乘的是对角缩放 1/(aspect·tan)、
// 1/tan，比值消掉），所以用 col3.xyz / col3.w 就得到纯旋转平移。
Dir camera_eye(const prim::Mat4& vp) {
  const double tw = double(vp.m[15]);
  if (std::abs(tw) < 1e-9) return Dir{};
  const double cx = double(vp.m[12]) / tw;
  const double cy = double(vp.m[13]) / tw;
  const double cz = double(vp.m[14]) / tw;
  // R 的三行 = vp 的三列（列主序 m[col*4+row] 里 col 是列）。
  const auto at = [&](int col, int row) { return double(vp.m[col * 4 + row]); };
  return Dir{-(at(0, 0) * cx + at(1, 0) * cy + at(2, 0) * cz),
             -(at(0, 1) * cx + at(1, 1) * cy + at(2, 1) * cz),
             -(at(0, 2) * cx + at(1, 2) * cy + at(2, 2) * cz)};
}

// 这个面朝向相机吗 —— 即**背面剔除**之后它还画不画。
//
// ★ 这是"能看见几个面"的唯一正确判据，不是"面心投影在不在视口内"。
//
//   我第一版用的是后者，结果六个面全"可见"：立方体边长只有 1、相机在 2.6 处，
//   六个面心投影到屏幕后全部落在 NDC ±1 之内 —— 包括背对相机的那三个。
//   真正决定"看不看得见"的是**光栅化 + 背面剔除**：法线与视线夹角超过 90°
//   的那三个面根本不会被光栅化，它们只是几何上投影到了视口里而已。
//
//   这个区别正是 D9 的核心：用户说"只有一个面"，指的也是剔完之后的那个面。
bool face_faces_camera(int face, Dir eye) {
  const Dir n = face_dir(face);
  const Dir center{n.x * 0.5, n.y * 0.5, n.z * 0.5};
  const Dir to_eye{eye.x - center.x, eye.y - center.y, eye.z - center.z};
  return dot(n, to_eye) > 0.0;
}

// 面心是否落在视口内（只判断"没被裁掉"，**不**用于判断可见性）。
bool face_center_in_view(const prim::Mat4& vp, int face, NdcPoint* out = nullptr) {
  const Dir n = face_dir(face);
  const NdcPoint p = to_ndc(vp, Dir{n.x * 0.5, n.y * 0.5, n.z * 0.5});
  if (out != nullptr) *out = p;
  return p.in_front && std::abs(p.x) <= 1.0 + 1e-3 && std::abs(p.y) <= 1.0 + 1e-3;
}

// 直接读引擎的立方体顶点色。这是**兜底通路（cube.frag）真正吃的数据**，
// 也是用户那张"黄褐色"里"褐色"二字的候选来源，必须能量出来而不是靠读源码。
std::vector<float> cube_face_colors_rgb() {
  std::vector<float> out;
  const auto& verts = mba::cube_vertices_for_test();
  for (std::size_t f = 0; f < 6; ++f) {
    const auto& v = verts[f * 4];  // 每面 4 个顶点，同色
    out.push_back(float(v.color[0]) / 255.0f);
    out.push_back(float(v.color[1]) / 255.0f);
    out.push_back(float(v.color[2]) / 255.0f);
  }
  return out;
}

}  // namespace

// ============================================================================
// 第 1 组（主因 D）：默认姿态必须看得见**三个**面
// ============================================================================
//
// 这是 D9 的主因，也是"一整块"最廉价的解释：Kotlin 侧初始 q = (0,0,0,1)，
// camera_view_proj 把它还原成 eye = 2.6·(+Z)、正对 +Z 面 —— 屏上只有一个面。
// 一个面 + 常量环境光 = 一块纯色，与着色器、材质、光照全都无关。
//
// 修复：camera_view_proj 在收到单位四元数（用户还没拖动过）时，按与 Kotlin
// 侧 applyLocalRotation **同一乘序**右乘一个 35°/25° 的初始姿态。
//
// 这条用例的三重判别力：
//   ① 红 → 初始姿态没生效（或又被改回正对）：用户第一眼看到的就是一块方片；
//   ② 红 → 姿态乘序与 Kotlin 侧不一致（改成正对以外别的角，或者拿 yaw/pitch 反了）；
//   ③ 红 → 相机/投影的 y 方向约定翻了（+Y 面应该朝屏幕上方）。
TEST(PbrFlatBlockD9, DefaultPoseShowsThreeFacesNotOne) {
  mba::SceneRenderer renderer;
  const prim::Mat4 vp = renderer.camera_view_proj(0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.5f, nullptr);
  const Dir eye = camera_eye(vp);
  std::printf("[D9] 默认姿态 eye = (%+.3f, %+.3f, %+.3f)\n", eye.x, eye.y, eye.z);

  int visible_count = 0;
  for (int f = 0; f < 6; ++f) {
    const bool vis = face_faces_camera(f, eye);
    NdcPoint p{};
    const bool in_view = face_center_in_view(vp, f, &p);
    std::printf("[D9] 面 %s 面心 NDC=(%+.3f,%+.3f) 视口内=%d 背面剔除后可见=%d\n",
                face_name(f), p.x, p.y, int(in_view), int(vis));
    if (vis) ++visible_count;
  }
  std::printf("[D9] 默认姿态可见面数 = %d\n", visible_count);

  // 立方体透视下最多看见 3 个面；1 个面就是 D9 的原始症状。
  EXPECT_EQ(visible_count, 3)
      << "默认可视面数是 " << visible_count
      << " —— 只看见 1 个面时屏上必然是'一整块方块'，这就是 D9 的主因";

  // 三个可见面必须是 +X / +Y / +Z。这条钉住"乘序与符号"：
  // 写成 Ry*Rx 或者对 pitch 取反，可见面会变成别的组合，画面虽然"也有三个面"
  // 但方向与 Kotlin 手势不符（拖左往右跑），属于更难查的第二种错。
  EXPECT_TRUE(face_faces_camera(0, eye)) << "+X 面不可见 —— 初始 yaw 没生效或符号反了";
  EXPECT_TRUE(face_faces_camera(2, eye)) << "+Y 面不可见 —— 初始 pitch 没生效";
  EXPECT_TRUE(face_faces_camera(4, eye)) << "+Z 面不可见";
  EXPECT_FALSE(face_faces_camera(1, eye)) << "-X 面可见 —— 相机跑到了物体背面";
  EXPECT_FALSE(face_faces_camera(3, eye)) << "-Y 面可见 —— 相机在物体下方";
  EXPECT_FALSE(face_faces_camera(5, eye)) << "-Z 面可见";

  // 三个可见面**都不能被视口裁掉**：面心必须在 NDC ±1 内。
  // 只验可见性不够 —— 转得太狠时 +Y 面心可能已推到视口外，屏上只剩两个半面。
  for (int f : {0, 2, 4}) {
    EXPECT_TRUE(face_center_in_view(vp, f)) << "可见面 " << face_name(f)
                                            << " 的面心被推出了视口 —— 取景太偏";
  }

  // +Y 面心必须在屏幕**上方**（NDC +y）。这条是对 make_perspective 里
  // "y 取负"那次修正的独立复核：反了的话，pad 上被照亮的面会跑到底下，
  // 用户的第一反应是"光从下面照上来"。
  NdcPoint top{};
  (void)face_center_in_view(vp, 2, &top);
  ASSERT_TRUE(top.in_front);
  EXPECT_LT(top.y, -0.1) << "+Y 面心 NDC y=" << top.y
                         << " —— make_perspective 的 y 取负把上面翻到了下面";

  // 三个面心在屏幕上必须**两两分开**，不是挤成一团。
  auto ndc_of = [&](int f) {
    NdcPoint p{};
    (void)face_center_in_view(vp, f, &p);
    return p;
  };
  const NdcPoint px = ndc_of(0), py = ndc_of(2), pz = ndc_of(4);
  EXPECT_GT(std::hypot(px.x - py.x, px.y - py.y), 0.1) << "+X 与 +Y 面心在屏幕上重合";
  EXPECT_GT(std::hypot(pz.x - py.x, pz.y - py.y), 0.1) << "+Z 与 +Y 面心在屏幕上重合";
  EXPECT_GT(std::hypot(px.x - pz.x, px.y - pz.y), 0.1) << "+X 与 +Z 面心在屏幕上重合";
}

// ============================================================================
// 第 1b 组：用户拖动之后，初始姿态**不许**再来抢方向盘
// ============================================================================
//
// 初始姿态只允许作用于"用户从未动过"的那一个输入（单位四元数）。
// 判据写错（比如只看 qw 接近 1、或者干脆无条件覆盖）会出现两种都很难查的
// 症状：拖动被"吸回"初始角度；或者转满一圈后画面突然跳一下。
TEST(PbrFlatBlockD9, HomePoseDoesNotOverrideAUserDrag) {
  mba::SceneRenderer renderer;
  // 用户拖过一点点：绕 Y 转 8°（远小于初始 35°）。这个姿态必须**原样**被采用。
  const float hy = 8.0f * 3.14159265358979323846f / 360.0f;
  const float qy = std::sin(hy), qw = std::cos(hy);
  const prim::Mat4 vp = renderer.camera_view_proj(0.f, qy, 0.f, qw, 1.f, 0.f, 0.f, 1.5f, nullptr);
  const Dir eye = camera_eye(vp);
  std::printf("[D9] 拖动 8° 后 eye = (%+.3f, %+.3f, %+.3f)\n", eye.x, eye.y, eye.z);

  // 拖 8° 时相机几乎正对 +Z，所以 +Z 可见而 +X **不可见**。
  // 如果初始 35° 姿态被错误地叠加/覆盖上去（35°±8°），+X 面会跑进画面。
  EXPECT_TRUE(face_faces_camera(4, eye)) << "+Z 面不见了 —— 拖 8° 不该转到看不见正面";
  EXPECT_FALSE(face_faces_camera(0, eye))
      << "+X 面在只拖了 8° 时就可见 —— 初始 35° 姿态把用户的拖动覆盖掉了";

  // 且 +Y 面应当**不可见**（没俯仰，眼睛在赤道面上）—— 若初始 pitch 25°
  // 也被叠上去，+Y 会立刻可见。
  EXPECT_FALSE(face_faces_camera(2, eye))
      << "+Y 面在无俯仰的拖动下就可见 —— 初始 25° 俯仰被叠加到用户姿态上了";
}

// ============================================================================
// 第 2 组（成因 B）：环境项在默认中性环境下是**常量**
// ============================================================================
//
// 默认环境是中性灰度环境（kNeutralEnvironmentLinearGray = 0.18 线性）。
// 常量环境经辐照度卷积后仍是常量（∫L(n·i)di 与 n 无关）—— 实测 6 面
// 1536 个像素 R/G/B 全部相等（196..196）。
//
// 于是 pbr.slang 的
//     ambient = env_intensity * (env_diffuse(n) * diffuse + env_specular(...))
// 第一项对任何法线给同一个值：**面间差异只能由方向光与顶点色提供**。
//
// 这条用例的价值是划清责任边界：任何人想靠"让环境更丰富"来解决 D9，
// 这条会红，从而逼他先看 docs/t52-P2-d9-flat-block.md 里"为什么不动 IBL"。
TEST(PbrFlatBlockD9, NeutralIrradianceIsConstantSoDiffuseCannotDependOnNormal) {
  const auto& cfg = mbp::kIblNeutralConfig;
  mbp::IblEnvironment env;
  ASSERT_TRUE(mbp::make_neutral_environment(8, &env).ok());

  mbp::IblCubeMips irr;
  ASSERT_TRUE(mbp::build_ibl_irradiance(env, cfg, &irr).ok());

  std::uint8_t lo[3] = {255, 255, 255};
  std::uint8_t hi[3] = {0, 0, 0};
  std::size_t non_zero = 0;
  std::size_t pixels = 0;
  for (int f = 0; f < static_cast<int>(res::kCubeFaceCount); ++f) {
    // levels[m][face]：辐照度表只有 mip0 有意义。
    const std::vector<std::uint8_t>& face = irr.levels[f][0];
    ASSERT_FALSE(face.empty()) << "辐照度表第 " << face_name(f) << " 面是空的 —— 卷积没跑";
    const std::size_t n = face.size() / 4u;
    pixels += n;
    for (std::size_t i = 0; i < n; ++i) {
      const std::uint8_t* p = &face[i * 4u];
      for (int k = 0; k < 3; ++k) {
        lo[k] = std::min(lo[k], p[k]);
        hi[k] = std::max(hi[k], p[k]);
      }
      if (p[0] != 0 || p[1] != 0 || p[2] != 0) ++non_zero;
    }
  }
  ASSERT_GT(pixels, 0u);
  ASSERT_GT(non_zero, 0u) << "辐照度表全是 0 —— 环境光根本没有内容";

  std::printf("[D9] 辐照度 %zu 像素 R[%u..%u] G[%u..%u] B[%u..%u] 非零=%zu\n", pixels, lo[0],
              hi[0], lo[1], hi[1], lo[2], hi[2], non_zero);

  EXPECT_EQ(hi[0], lo[0]) << "辐照度 R 通道在 6 面上不相等 —— 中性环境已不是常量";
  EXPECT_EQ(hi[1], lo[1]) << "辐照度 G 通道在 6 面上不相等";
  EXPECT_EQ(hi[2], lo[2]) << "辐照度 B 通道在 6 面上不相等";

  EXPECT_GT(int(lo[0]) + int(lo[1]) + int(lo[2]), 0)
      << "辐照度是常量 0 —— 环境项整项为 0，那 D9 就只剩方向光在撑";
}

// ============================================================================
// 第 3 组（成因 C）：方向光是"几乎纯顶光"，暗面之间没有梯度
// ============================================================================
//
// 常量环境 + 近乎竖直的方向光 ⇒ 不受光的两个可见面拿到的**完全相同**。
// 这一组量两件事：
//   ① 方向光的竖直分量（决定"顶面受光、两个侧面不受光"）；
//   ② 三个可见面里有几个受光 —— 这个数必须 < 3，且 >= 1。
//
// 红意味着：光照参数被改到"三个面全亮"或"三个面全灭"。前者说明 n·l 的上半球
// 判定写错（abs 或 max(0,·) 位置错），后者说明整屏只剩常量环境项。
TEST(PbrFlatBlockD9, DirectLightGivesTheThreeVisibleFacesDistinctIntensity) {
  const Dir L = {kLightDirX, kLightDirY, kLightDirZ};
  const double llen = std::sqrt(dot(L, L));
  ASSERT_GT(llen, 1e-9);
  const Dir ln = {L.x / llen, L.y / llen, L.z / llen};

  // 竖直分量是三者最大，且显著大于 0.7 —— 这是"光从上面来"的量化表述。
  EXPECT_GT(ln.y, 0.70) << "kLightDir 的竖直分量只剩 " << ln.y << " —— 光不再主要来自上方";
  EXPECT_LT(kLightDirX, kLightDirY);
  EXPECT_LT(kLightDirZ, kLightDirY);

  mba::SceneRenderer renderer;
  const prim::Mat4 vp = renderer.camera_view_proj(0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.5f, nullptr);
  const Dir eye = camera_eye(vp);

  double ndotl[6] = {0, 0, 0, 0, 0, 0};
  int visible_count = 0;
  int lit_count = 0;
  for (int f = 0; f < 6; ++f) {
    const Dir n = face_dir(f);
    ndotl[f] = dot(n, ln);
    const bool vis = face_faces_camera(f, eye);
    if (!vis) continue;
    ++visible_count;
    if (ndotl[f] > 0.0) ++lit_count;
    std::printf("[D9] 面 %s ndotl=%+.4f 可见=1\n", face_name(f), ndotl[f]);
  }
  std::printf("[D9] 可见面=%d 其中受光=%d\n", visible_count, lit_count);

  ASSERT_EQ(visible_count, 3) << "可见面数不是 3 —— 见第 1 组用例（默认姿态）";

  // 这条断言的第一版写的是"至少有一个可见面不受光"，它**红了**，而红得对：
  // 修好初始姿态（35°/25°）之后，可见的三个面是 +X/+Y/+Z，它们的 n·l 分别是
  // +0.447 / +0.844 / +0.298 —— **全部 > 0**。之前"两个暗面同色"的结论是
  // "正对 +Z 时只看得见一个面、另外那两个根本没进画面"造成的假象，不是光照问题。
  //
  // 所以正确的不变量是：三个可见面**全部受光，且强度两两可分**（最小差 > 0.1）。
  // 这才是"顶上最亮、两个侧面次之、且侧面之间也分得开"的量化表述。
  EXPECT_EQ(lit_count, 3)
      << "有可见面不受光 —— 常量环境项会让它和另一个不受光面完全同色（D9 的成因 C）";

  for (int i = 0; i < 6; ++i) {
    if (!face_faces_camera(i, eye)) continue;
    for (int j = i + 1; j < 6; ++j) {
      if (!face_faces_camera(j, eye)) continue;
      EXPECT_GT(std::abs(ndotl[i] - ndotl[j]), 0.1)
          << "可见面 " << face_name(i) << "(n·l=" << ndotl[i] << ") 与 " << face_name(j)
          << "(n·l=" << ndotl[j] << ") 的受光强度只差 " << std::abs(ndotl[i] - ndotl[j])
          << " —— 两个面亮度接近，屏上看着像同一块";
    }
  }

  // 顶面（+Y）必须是三个可见面里受光**最强**的那个。
  // 红意味着方向光或初始姿态的方向约定变了，画面会变成"侧面最亮"。
  for (int f : {0, 4}) {
    EXPECT_GT(ndotl[2], ndotl[f]) << "+Y 面的 n·l(" << ndotl[2] << ") 不大于 " << face_name(f)
                                  << "(" << ndotl[f] << ") —— 顶面不再是最亮的那个";
  }
}

// ============================================================================
// 第 4 组（成因 A）：立方体顶点色 —— 同一基色、按朝向压暗，且**不偏黄**
// ============================================================================
//
// 用户描述里"黄褐色"三个字是有出处的：改之前 kFaces 给 +Z 面 0.95/0.80/0.20、
// -Z 面 0.95/0.55/0.15 —— 都是黄褐系。而默认取景正好只看见 +Z 面，
// 于是"一整块黄褐色"逐字成立。
//
// 现在六个面共用同一中性冷灰基色，只用朝向系数压暗。这条用例钉三件事：
//   ① 六个面的色相**必须一致**（R/G/B 比例相同）—— 否则面与面之间会串色；
//   ② 朝向系数必须真的把面压暗（+Y > +Z > +X > …），否则"暗面之间"仍分不开；
//   ③ 基色必须**不偏黄**（B 分量不得低于 R）—— 这是"黄褐色"这个词的直接对手。
TEST(PbrFlatBlockD9, CubeFaceColorsShareOneHueAndDarkenByOrientation) {
  const std::vector<float> c = cube_face_colors_rgb();
  ASSERT_EQ(c.size(), 18u);

  const auto ch = [&](int face, int k) { return c[std::size_t(face) * 3 + std::size_t(k)]; };
  const auto lum = [&](int face) {
    return 0.2126f * ch(face, 0) + 0.7152f * ch(face, 1) + 0.0722f * ch(face, 2);
  };

  for (int f = 0; f < 6; ++f) {
    std::printf("[D9] 面 %s 顶点色 = (%.3f, %.3f, %.3f) 亮度 %.3f\n", face_name(f), ch(f, 0),
                ch(f, 1), ch(f, 2), lum(f));
  }

  // ① 同一色相：每个面的 R:G:B 比例必须与最亮面相同（都等于基色）。
  //    比较"归一化到 R=1 之后的比值"，容差 0.02 只放过 8bit 量化误差。
  const int ref = 2;  // +Y 最亮
  ASSERT_GT(ch(ref, 0), 0.01f);
  for (int f = 0; f < 6; ++f) {
    if (ch(f, 0) < 0.01f) continue;
    EXPECT_NEAR(ch(f, 1) / ch(f, 0), ch(ref, 1) / ch(ref, 0), 0.02f)
        << "面 " << face_name(f) << " 的 G/R 与 +Y 面不同 —— 六个面不再共用一个色相";
    EXPECT_NEAR(ch(f, 2) / ch(f, 0), ch(ref, 2) / ch(ref, 0), 0.02f)
        << "面 " << face_name(f) << " 的 B/R 与 +Y 面不同";
  }

  // ② 不偏黄：蓝分量**不得低于**红分量。黄褐色 = B 显著低于 R，
  //    这正是改之前 0.20 / 0.15 的样子。这条是"黄褐色"的直接对手。
  EXPECT_GE(ch(ref, 2), ch(ref, 0))
      << "立方体基色的 B(" << ch(ref, 2) << ") 低于 R(" << ch(ref, 0)
      << ") —— 基色偏黄，用户会再次看到'黄褐色'";

  // ③ 朝向系数真的分得开：+Y 最亮，且最亮与最暗之间的亮度比 >= 2。
  //    比例太小（比如全 0.9/0.85/0.8）时，八个面看着仍是一块。
  int brightest = 0, darkest = 0;
  for (int f = 1; f < 6; ++f) {
    if (lum(f) > lum(brightest)) brightest = f;
    if (lum(f) < lum(darkest)) darkest = f;
  }
  EXPECT_EQ(brightest, 2) << "最亮的面不是 +Y —— 朝向系数与光照方向不一致";
  ASSERT_GT(lum(darkest), 0.001f);
  EXPECT_GE(lum(brightest) / lum(darkest), 2.0f)
      << "+Y(" << lum(brightest) << ") 与最暗面(" << lum(darkest)
      << ") 的亮度比只有 " << lum(brightest) / lum(darkest) << " —— 面间分不开";

  // 三个可见面的亮度必须两两可分（相差 >= 8%，约 20/255）。
  // 这条直接对应"六面不分"：可见面之间的亮度差低于 8% 时，压缩/看片时会当成同色。
  const int vis[3] = {0, 2, 4};  // +X, +Y, +Z（默认姿态的可见面）
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const float a = lum(vis[i]), b = lum(vis[j]);
      const float rel = std::abs(a - b) / std::max(a, b);
      EXPECT_GE(rel, 0.08f) << "可见面 " << face_name(vis[i]) << " 与 " << face_name(vis[j])
                            << " 的亮度只差 " << rel * 100.0f << "% —— 看起来仍是同一块";
    }
  }
}

// ============================================================================
// 第 5 组：材质基色 → GPU 的搬运必须逐参数到位
// ============================================================================
//
// albedo 走的是 Material → InstanceAttribs → 实例顶点流。P1 把它改成
// "按 kMaterialParamRoutes 表搬运"之后，这条通道里不再有手抄字段 —— 但
// "表里有、搬过去却为 0"这类错**仍然可能**（route 指向了错的 offset）。
TEST(PbrFlatBlockD9, MaterialBaseColorReachesTheGpuWithoutHueShift) {
  const auto* white = mbp::find_material_preset(mbp::kMaterialPresetDefault);
  const auto* gold = mbp::find_material_preset(mbp::kMaterialPresetGold);
  const auto* wood = mbp::find_material_preset(mbp::kMaterialPresetWood);
  ASSERT_NE(white, nullptr);
  ASSERT_NE(gold, nullptr);
  ASSERT_NE(wood, nullptr);

  for (const mbp::MaterialPreset* p : {white, gold, wood}) {
    mbp::InstanceAttribs ia{};
    const mbp::u32 moved = mbp::upload_material_params(p->desc.params, &ia);
    ASSERT_EQ(moved, mbp::kMaterialParamRouteCount)
        << "预设 " << p->name << " 只搬了 " << moved << "/" << mbp::kMaterialParamRouteCount
        << " 条 route";

    for (int c = 0; c < 3; ++c) {
      EXPECT_NEAR(ia.base_color[c], p->desc.params.base_color[c], 1e-6f)
          << "预设 " << p->name << " 的 base_color[" << c << "] 在搬运中变了形状";
    }
    EXPECT_NEAR(ia.roughness, p->desc.params.roughness, 1e-6f) << p->name;
    EXPECT_NEAR(ia.metallic, p->desc.params.metallic, 1e-6f) << p->name;
  }

  // 不同预设必须搬成不同的基色，否则"albedo 被某个固定色钉死"就在这一层成立。
  mbp::InstanceAttribs a{};
  mbp::InstanceAttribs b{};
  (void)mbp::upload_material_params(gold->desc.params, &a);
  (void)mbp::upload_material_params(wood->desc.params, &b);
  const float dr = a.base_color[0] - b.base_color[0];
  const float dg = a.base_color[1] - b.base_color[1];
  const float db = a.base_color[2] - b.base_color[2];
  EXPECT_GT(std::sqrt(dr * dr + dg * dg + db * db), 0.1f)
      << "金与木头的基色在 GPU 侧几乎相同 —— 材质搬运把它们抹平了";
}

// ============================================================================
// 第 6 组：反向断言 —— 若画面仍是一块，问题只能在几何/顶点流上
// ============================================================================
//
// 上面几组都在"输入侧"。它们都对而画面仍平，就只剩一种可能：看得见的三个面
// 在屏幕上其实只画出了一个 —— 顶点流错位会让六个面塌到一起。
//
// 这一组用反射契约钉住：pbrSceneVS 的顶点属性必须是 location 0..3
// （含 location 1 的法线），且实例流从 location 4 起。
TEST(PbrFlatBlockD9, VertexAndInstanceStreamsDoNotOverlapOrCollapse) {
  const reflect::EntryKey vs{"pbr", "pbrSceneVS", "vertex"};
  auto layout = reflect::make_vertex_layout(vs);
  ASSERT_TRUE(layout.ok()) << layout.status().message;

  std::vector<res::u32> vertex_locs;
  std::vector<res::u32> instance_locs;
  for (const auto& a : layout.value().attributes) {
    (a.binding == 0 ? vertex_locs : instance_locs).push_back(a.location);
  }
  std::sort(vertex_locs.begin(), vertex_locs.end());
  std::sort(instance_locs.begin(), instance_locs.end());

  EXPECT_EQ(vertex_locs, (std::vector<res::u32>{0u, 1u, 2u, 3u}))
      << "pbrSceneVS 的顶点属性 location 不是 0..3 —— 顶点流错位会让面与面重叠";
  ASSERT_FALSE(instance_locs.empty()) << "pbrSceneVS 没有实例属性 —— 模型矩阵无处可来";
  EXPECT_GE(instance_locs.front(), 4u)
      << "实例流从 location " << instance_locs.front()
      << " 开始 —— 与顶点属性 0..3 抢号，两股流会互相覆盖（面塌成一块）";

  // 法线输入必须存在且是**逐顶点**的：第 3/4 组的结论都建立在
  // "片元拿到的法线逐面不同"这个前提上。法线塌成常量，六个面在光照上完全等价。
  const auto it = std::find_if(layout.value().attributes.begin(), layout.value().attributes.end(),
                               [](const res::VertexAttribute& a) { return a.location == 1u; });
  ASSERT_NE(it, layout.value().attributes.end()) << "pbrSceneVS 的 location 1（法线）不见了";
  EXPECT_EQ(it->binding, 0u) << "法线不在顶点流（binding 0）里 —— 它必须是逐顶点的";
}
