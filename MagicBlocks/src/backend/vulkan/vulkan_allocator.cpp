// MagicBlocks —— Vulkan 后端:L1 分页内存分配器实现(VMA v3.5.0 + 桶内空闲链表)
//
// ============================================================================
// 【VMA 唯一注入点】全仓只有本 TU 可以 include <vk_mem_alloc.h>,也只有本 TU 可以
// #define VMA_IMPLEMENTATION。门控 tools/check_no_raw_alloc.py 对这两条做结构性断言
// (第 1 条 + 第 2 条)。因此 VmaAllocator / VmaAllocation / VmaAllocationInfo /
// VkMemoryRequirements 只出现在本文件里;vulkan_allocator.h 对外只见
// std::unique_ptr<Impl>(pimpl)。
// ============================================================================
#include "backend/vulkan/vulkan_allocator.h"

#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

// CMake 已按变体给出 VMA 的 -I(third_party/_install/vma-v3.5.0/<variant>/include)。
// 下面这段是**兜底**:只在 <vk_mem_alloc.h> 真的找不到时才派生一条指向池的相对路径,
// 绝不覆盖正常的 include 搜索。理由:本 TU 是全仓唯一带 VMA_IMPLEMENTATION 的文件,
// 若有人把它单独喂给编译器做语法检查(或新工程忘了加 -I),我们希望报出真实错误,
// 而不是被 include 失败挡住。
// VK_IMPLICIT_DEDICATED_ALLOCATION_HEADER 同时给兜底路径配套设置:让 VMA 能探测到
// VK_KHR_dedicated_allocation 扩展头,于是 spec §6.2-7「不建 dedicated allocation」
// 可以由我们显式 VMA_ALLOCATOR_CREATE_KHR_DEDICATED_ALLOCATION_BIT 保证,
// 而不是靠"VMA 没探测到扩展所以恰好不会 dedicated"这种环境偶然。
#if !defined(__has_include)
#define __has_include(x) 0
#endif
// VMA_IMPLEMENTATION 必须在本 TU **唯一的** VMA include 之前定义(全仓唯一)。
// 注意:写在 include 之后虽然"看起来"定义了,但 VMA 头里的实现段早已按未定义处理过,
// 结果是"只有声明没有实现",到链接期才炸(LNK2019)。所以必须在下面这段之前。
// VMA 是**第三方全内联头**,在 /W4 下会吐 ~20 条 C4100/C4189/C4324(它自己是 /W3 构建的)。
// 抑制范围**严格限定在 VMA include 前后**,不留到本 TU 其余部分 ——
// 否则我们自己的分配器代码会被静默降级,门控形同虚设。
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100)  // 未引用的形参(VMA 的虚函数空实现)
#pragma warning(disable : 4189)  // 局部变量已初始化但未引用
#pragma warning(disable : 4324)  // 结构因对齐说明符被填充
#endif
#define VMA_IMPLEMENTATION
// Android 的 libvulkan.so 只导出 Vulkan **1.0** 符号：vkGetBufferMemoryRequirements2 /
// vkBindBufferMemory2 / vkGetPhysicalDeviceProperties2 等 1.1 核心函数在链接期直接
// undefined symbol。
//
// VMA 3.5.0 在「未定义 VMA_STATIC_VULKAN_FUNCTIONS 且未定义 VK_NO_PROTOTYPES」时
// **默认把 VMA_STATIC_VULKAN_FUNCTIONS 设为 1**，于是走 ImportVulkanFunctions_Static()，
// 在 1.1 分支里把这些函数当链接符号取地址 —— 这就是 undefined symbol 的来源。
// 所以 Android 上必须显式把 STATIC 压成 0，逼 VMA 走 DYNAMIC 分支
// （通过我们填的 pVulkanFunctions 用 vkGetInstanceProcAddr/vkGetDeviceProcAddr 解析）。
#if defined(__ANDROID__)
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#endif
// 注意三点:
//   1. __has_include 的探测形式必须和实际 #include 的形式**完全一致**
//      (<...> 与 "..." 的搜索起点不同,探到的未必是真正被包含的那个)。
//   2. 本文件**只有这一处** VMA include —— 再多写一条 #include <vk_mem_alloc.h>
//      会让 __has_include(<vk_mem_alloc.h>) 在没加 -I 时又变回 fatal C1083,
//      兜底就白写了。
//   3. 两条兜底分支必须让 VMA 的 __has_include 也命中 VK_KHR_dedicated_allocation
//      扩展头,否则 VMA 会关掉 dedicated 相关代码,我们那句显式
//      VMA_ALLOCATOR_CREATE_KHR_DEDICATED_ALLOCATION_BIT 会被 VMA_ASSERT 打中。
#if !__has_include(<vk_mem_alloc.h>)
#if __has_include("../../third_party/_install/vma-v3.5.0/release/include/vk_mem_alloc.h")
#define VK_IMPLICIT_DEDICATED_ALLOCATION_HEADER \
  "../../third_party/_install/vma-v3.5.0/release/include/vulkan/vulkan.h"
#include "../../third_party/_install/vma-v3.5.0/release/include/vk_mem_alloc.h"  // VMA 唯一 include
#elif __has_include("../third_party/_install/vma-v3.5.0/release/include/vk_mem_alloc.h")
#define VK_IMPLICIT_DEDICATED_ALLOCATION_HEADER \
  "../third_party/_install/vma-v3.5.0/release/include/vulkan/vulkan.h"
#include "../third_party/_install/vma-v3.5.0/release/include/vk_mem_alloc.h"  // VMA 唯一 include
#elif __has_include("../../../third_party/_install/vma-v3.5.0/release/include/vk_mem_alloc.h")
#define VK_IMPLICIT_DEDICATED_ALLOCATION_HEADER \
  "../../../third_party/_install/vma-v3.5.0/release/include/vulkan/vulkan.h"
#include "../../../third_party/_install/vma-v3.5.0/release/include/vk_mem_alloc.h"  // VMA 唯一 include
#else
#include <vk_mem_alloc.h>  // VMA 唯一 include;让编译器报出原始缺失错误
#endif
#else
#include <vk_mem_alloc.h>  // VMA 唯一 include
#endif

#if defined(_MSC_VER)
#pragma warning(pop)  // 第三方 VMA 头到此为止,下面恢复 /W4 
#endif

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>  // 【t52 t19】log_vma_stats 的桌面分支用 std::fprintf/std::fopen
#include <string>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>  // 【t52 t19】log_vma_stats 的 Android 分支用 __android_log_print
#endif

#include "backend/vulkan/vk_common.h"  // fmt_err / VulkanContext:Vk 类型只在本 TU 出现
#include "backend/vulkan/vulkan_resource_common.h"  // 页物理内存注册表(sync_page_memory)

namespace magicblocks::backend {

namespace {

using device::Result;
using device::Status;

// 桶数 = static_cast<u32>(MemoryKind::Staging) + 1;与 AllocatorStats::kMemoryKindCount 对齐。
constexpr u32 kKindCount = resources::AllocatorStats::kMemoryKindCount;
// 链表里表示"没有"的下标。
constexpr u32 kNoLink = 0xFFFFFFFFu;
constexpr u32 kNoPage = 0xFFFFFFFFu;
// 页内 64 KiB 槽位上限。设备页 64 MB/64 KiB = 1024 槽,Host 页 8 MB/64 KiB = 128 槽,
// 离上限都很远;这条断言让"有人把页调到 4 GiB+"在构造期就红,而不是让 offset 在
// pack() 里静默超宽(rulings 裁定 3)。
constexpr u64 kMaxSlotsPerPage = 65536;
// 全部桶都受预算硬约束(M6:不静默降级)。
constexpr u32 kBudgetAllKinds = (1u << kKindCount) - 1u;
// reserve_pages 单次请求的页数上界:防手滑一次要上千页把显存吃光。
constexpr u32 kMaxPagesPerReserve = 256;

u32 kind_index(MemoryKind k) { return static_cast<u32>(k); }

bool kind_in_range(MemoryKind k) { return kind_index(k) < kKindCount; }

u64 align_up(u64 value, u64 alignment) {
  if (alignment <= 1) return value;
  return (value + alignment - 1) / alignment * alignment;
}

bool is_power_of_two(u64 v) { return v != 0 && (v & (v - 1)) == 0; }

const char* kind_name(MemoryKind k) {
  switch (k) {
    case MemoryKind::Vertex: return "Vertex";
    case MemoryKind::Index: return "Index";
    case MemoryKind::Uniform: return "Uniform";
    case MemoryKind::Texture: return "Texture";
    case MemoryKind::Staging: return "Staging";
  }
  return "?";
}

// 【t52 t20】桶页的**用途**分类（写进审计表，回答"这块内存要拿来干什么"）。
//
// 与 kind_name 的区别：kind_name 说的是"桶"，purpose 说的是"用途"。
// 两者大多同名，但语义不同 —— 审计表里要按**用途**判断"是否真的需要 CPU 访问"。
//   Vertex / Index  → GPU 只读，CPU 只在初始化时写一次（上传后不再碰）
//   Uniform         → 每帧 CPU 写、GPU 读
//   Texture         → GPU 采样读
//   Staging         → CPU 写、GPU 读，**唯一必须常驻 CPU 可访问的桶**
const char* purpose_of_kind(MemoryKind k) {
  switch (k) {
    case MemoryKind::Vertex: return "vertex";
    case MemoryKind::Index: return "index";
    case MemoryKind::Uniform: return "uniform";
    case MemoryKind::Texture: return "texture";
    case MemoryKind::Staging: return "staging";
  }
  return "other";
}

// M6 报错文案:必须同时出现「需要 / 已有 / 预算」三个数
// (plans-l1 §6 Allocator.OverBudgetFails 会断言这三个数都在 message 里)。
std::string budget_message(MemoryKind k, u64 need_this, u64 need_total, u64 have, u64 budget) {
  return std::string("内存预算不足: 需要 ") + std::to_string(need_total) + " 字节(本次 " +
         std::to_string(need_this) + " 字节);已有 " + std::to_string(have) + " 字节;预算 " +
         std::to_string(budget) + " 字节 [桶 " + kind_name(k) + "]";
}

// 【t52 t19】给一次 VMA allocation 命名。
//
// 为什么必须命名：vmaBuildStatsString 的 JSON 里每条 allocation 都会带 pName，
// 没有名字的话 4 GB 拆出来只能看到一堆没有意义的 VmaAllocation 指针，仍然等于没溯源。
// 有了名字，JSON 就能直接说"这 48600 KB 是 swapchain.ms[2]，那 24300 KB 是 swapchain.depth[1]"。
//
// vmaSetAllocationName 会**自己复制**字符串（见 vk_mem_alloc.h "you can free it after this
// call"），所以传临时 std::string 的 c_str() 是安全的，不必关心生命周期。
void name_allocation(VmaAllocator vma, VmaAllocation allocation, const char* name) {
  if (vma == VK_NULL_HANDLE || allocation == VK_NULL_HANDLE || name == nullptr) return;
  vmaSetAllocationName(vma, allocation, name);
}

// ---------------------------------------------------------------- t20:请求审计
//
// 每一次 vmaAllocateMemory 都留一条记录，回答三件事：
//   ① 我们**请求**了什么（usage / requiredFlags / preferredFlags）
//   ② VMA **实际给了**哪个 memoryTypeIndex，以及该类型的真实 propertyFlags
//   ③ 这次分配**到底需不需要 CPU 访问**（按用途判断，不按代码习惯）
//
// 为什么①②要并排记：本机是 UMA，只有 Type0(DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT)
// 和 Type1(…|HOST_CACHED)，没有"纯 DEVICE_LOCAL、CPU 不可见"的类型。于是
// `requiredFlags=DEVICE_LOCAL` 这个请求在**纸面上**很克制，实际却把一切都塞进了
// 带 HOST_COHERENT 的那一类。只有把"请求"和"命中"并排看，这个落差才看得见。
//
// 不参与任何分配决策：只有 Impl 里的一根 vector + 在分配后 push 一条。
struct AllocationAudit {
  std::string name;      // pName（分配后补，见 record_audit_name）
  u64 size = 0;          // 请求字节数
  u32 memory_type_index = 0;
  u32 usage = 0;         // VmaMemoryUsage（请求）
  u32 required_flags = 0;
  u32 preferred_flags = 0;
  u32 alloc_flags = 0;   // VmaAllocationCreateFlags（请求）
  u32 actual_flags = 0;  // memoryTypes[memory_type_index].propertyFlags（实际）
  u32 heap_index = 0;
  const char* purpose = "other";
  bool device_local_requested = false;
  bool needs_cpu_access = false;
  // 【t52 t20】这条分配是否用了专用 VmaPool（aci.pool != VK_NULL_HANDLE）。
  // 没有它就无法从审计表直接判断"池到底有没有生效"。
  bool used_pool = false;
};

// VkMemoryPropertyFlagBits 的位名（只用于日志，写成位串比数字好读得多）。
std::string flags_string(u32 f) {
  std::string s;
  auto add = [&s](const char* n) {
    if (!s.empty()) s += '|';
    s += n;
  };
  if (f & 0x1u) add("DEVICE_LOCAL");
  if (f & 0x2u) add("HOST_VISIBLE");
  if (f & 0x4u) add("HOST_COHERENT");
  if (f & 0x8u) add("HOST_CACHED");
  if (f & 0x10u) add("LAZILY_ALLOCATED");
  if (f & 0x20u) add("PROTECTED");
  if (f & 0x40u) add("DEVICE_COHERENT");
  if (f & 0x80u) add("DEVICE_UNCACHED");
  if (s.empty()) s = "0";
  return s;
}

// VmaMemoryUsage 的短名（只用于日志）。
const char* usage_name(u32 u) {
  switch (static_cast<VmaMemoryUsage>(u)) {
    case VMA_MEMORY_USAGE_UNKNOWN: return "UNKNOWN";
    case VMA_MEMORY_USAGE_GPU_ONLY: return "GPU_ONLY";
    case VMA_MEMORY_USAGE_CPU_ONLY: return "CPU_ONLY";
    case VMA_MEMORY_USAGE_CPU_TO_GPU: return "CPU_TO_GPU";
    case VMA_MEMORY_USAGE_GPU_TO_CPU: return "GPU_TO_CPU";
    case VMA_MEMORY_USAGE_CPU_COPY: return "CPU_COPY";
    case VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED: return "GPU_LAZILY_ALLOCATED";
    case VMA_MEMORY_USAGE_AUTO: return "AUTO";
    case VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE: return "AUTO_PREFER_DEVICE";
    case VMA_MEMORY_USAGE_AUTO_PREFER_HOST: return "AUTO_PREFER_HOST";
  }
  return "?";
}

// 【t52 t20】改造开关。
//
// 为什么要开关而不是直接改死：t20 的四项改造必须**一次只改一个**才能归因，而每换
// 一个都要重新 `gradle clean assembleDebug` 再装机（实测增量构建会产出异常 APK）。
// 用运行时开关就能同一个包跑多组，把"省了多少"干净地归到某一项上。
//
// 通道选择（实测过的三条路，只有第一条能用）：
//   ✗ setprop / 环境变量：本机 ro.debuggable=0，`adb shell "VAR=x am start"` 的 env
//     不会传给 app 进程（zygote fork 时环境被重置），wrap.sh 也需要 debuggable。
//   ✗ adb shell run-as：能进 app 沙箱，但改不了进程启动时的环境。
//   ✓ 文件标志：app 启动时读 /data/local/tmp/mb_t20_flags.txt。该目录是
//     drwxrwx--x shell:shell，app 进程作为 other 有 x（可穿过）但**没有 r**，
//     所以直接 fopen 会 EACCES —— 真正可行的是让 adb 把值 push 进 **app 自己的**
//     files 目录（app 读自己的数据目录永远有权）。见 t20-one-run.ps1。
//   读不到文件 ⇒ 全部走默认值 ⇒ 行为与改造前一致（基线）。
//
// 文件格式：一行一个 key=value，# 开头是注释。支持的 key：
//   pool=1            ① 图像专用 pool
//   block_mb=32       ① pool 块大小（MB）
//   gpufix=1|2        ③ GPU_ONLY 显式点名 Type1(HOST_CACHED) / Type0(HOST_COHERENT)
AllocatorConfig apply_t20_flags(const AllocatorConfig& in) {
  AllocatorConfig c = in;
#if defined(__ANDROID__)
  const char* kFlagFiles[] = {"/data/data/com.magicblocks.pad/files/mb_t20_flags.txt",
                              "/data/user/0/com.magicblocks.pad/files/mb_t20_flags.txt"};
  std::FILE* f = nullptr;
  for (const char* path : kFlagFiles) {
    f = std::fopen(path, "rb");
    if (f != nullptr) break;
  }
  if (f == nullptr) {
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                        "[FLAGS] 未找到 mb_t20_flags.txt（两个候选路径都打不开），全部参数取默认值");
#else
    std::fprintf(stderr, "[FLAGS] 未找到 mb_t20_flags.txt，全部参数取默认值\n");
#endif
    return c;
  }
  char line[160];
  bool any = false;
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    // 去掉行尾 CR/LF
    for (char* q = line; *q != '\0'; ++q) {
      if (*q == '\r' || *q == '\n') { *q = '\0'; break; }
    }
    char* s = line;
    while (*s == ' ' || *s == '\t') ++s;
    if (*s == '#' || *s == '\0') continue;
    char key[32] = {};
    char val[32] = {};
    if (std::sscanf(s, "%31[^=]=%31s", key, val) != 2) continue;
    const unsigned long v = std::strtoul(val, nullptr, 10);
    if (std::strcmp(key, "pool") == 0) {
      c.image_dedicated_pool = (v != 0);
      if (c.image_dedicated_pool && c.image_pool_block_size == 0) {
        c.image_pool_block_size = 32ull * 1024 * 1024;
      }
      any = true;
    } else if (std::strcmp(key, "block_mb") == 0) {
      if (v > 0 && v <= 512) c.image_pool_block_size = static_cast<u64>(v) * 1024ull * 1024ull;
      any = true;
    } else if (std::strcmp(key, "gpufix") == 0) {
      if (v <= 2) c.gpu_only_memory_type_index = static_cast<u32>(v);
      any = true;
    }
  }
  std::fclose(f);
  // 【t52 t20 修】读完必须回显生效值。之前只有 `(void)any;`，一行日志都没有 ——
  // 于是"flag 文件写没写进去/被没被解析"只能靠猜，而脚本 summary 里的 flags=...
  // 是**脚本自己的变量**，不是 app 读到的，不能当证据。
  // 下面这行才是 app 亲自打的：它证明文件真的被打开、key 真的被识别。
#if defined(__ANDROID__)
  __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                      "[FLAGS] 已读取 mb_t20_flags.txt: pool=%d block_mb=%llu gpufix=%u "
                      "parse_ok=%d",
                      c.image_dedicated_pool ? 1 : 0,
                      static_cast<unsigned long long>(c.image_pool_block_size / (1024ull * 1024ull)),
                      static_cast<unsigned>(c.gpu_only_memory_type_index),
                      any ? 1 : 0);
#else
  std::fprintf(stderr, "[FLAGS] 已读取 mb_t20_flags.txt: pool=%d block_mb=%llu gpufix=%u\n",
               c.image_dedicated_pool ? 1 : 0,
               static_cast<unsigned long long>(c.image_pool_block_size / (1024ull * 1024ull)),
               static_cast<unsigned>(c.gpu_only_memory_type_index));
#endif
#else
  (void)c;
#endif
  return c;
}

}  // namespace

// ============================================================================
// Impl:全部 VMA 状态与页/桶状态(本 TU 外不可见)。
// ============================================================================
struct VulkanPagingAllocator::Impl {
  // 反向指针:页注册表要按 IMemoryAllocator* 记页,而 Impl 只是它的成员,
  // 所以在 create_page 里需要 owner 才能调 sync_page_memory。
  VulkanPagingAllocator* owner = nullptr;

  // 【t52 t20】请求审计账：每次 vmaAllocateMemory 一条，**永不回收**（只增不减）。
  // 它是"我们向驱动要过什么"的完整历史，删掉条目就等于删掉证据，所以释放页时不动它。
  // 只在 log_allocation_audit 里被遍历一次，不进热路径。
  std::vector<AllocationAudit> audit;
  // 审计表打印水位：只打上次之后新增的那些（见 log_vma_stats 里的说明）。
  mutable std::size_t audit_printed = 0;

  // ------------------------------------------------------------ 子块表示
  //
  // 页内子块统一用「槽位下标 = 页内几何位置」表达:子块 i 的**几何起点**
  // geom(i) = i * 64 KiB(所有子块都从 64 KiB 边界开始,这是 rulings 裁定 3 的
  // 直接后果:任何成功返回的 ResourceId::offset 必是 64 KiB 的整数倍)。
  // 子块条目数 ≤ 页槽位数(设备页 1024、Host 页 128),页有空洞时条目被删掉、
  // geom 由下标推出 —— 所以"删条目"不影响几何关系。
  //
  // 空闲链表:每页一条严格按 offset 升序的单链表(prev/next 是页内下标),
  // 因为页内子块天然按 geom 升序,插入位置左右两根是 O(1) 推出的。
  struct Slot {
    u64 offset = 0;   // 子块起点(64 KiB 对齐)
    u64 size = 0;     // 活块 = 请求字节数;空闲块 = 0(容量见 cap)
    u64 cap = 0;      // 本子块的几何容量(到下一个子块起点为止;最后一个到页尾)
    u64 id = 0;       // 逻辑槽位号(活块才有意义)
    u32 prev_free = kNoLink;
    u32 next_free = kNoLink;
    bool in_free_list = false;
  };

  struct Page {
    u32 id = kNoPage;
    MemoryKind kind = MemoryKind::Vertex;
    resources::PageKind page_kind = resources::PageKind::Device;
    u64 page_size = 0;
    u64 slot_count = 0;     // 64 KiB 槽位数 = page_size / kPackGranularity
    u64 bytes_in_use = 0;   // 活子块 size 之和(不含对齐填充)
    u64 bytes_reserved = 0; // 已切出区间之和(含对齐填充)
    u32 live = 0;
    u64 idle_frames = 0;    // 连续空置帧数
    bool in_flight = false; // 有在途帧引用 → 不得退回 VMA
    bool host_mapped = false;
    // **本页当前有几个 vmaMapMemory 建立的映射**(VMA 内部 m_MapCount 的副本)。
    // VMA 的 unmap 不幂等:多还一次 → BlockAllocUnmap 断言;少还一次 →
    // ~VmaAllocation_T 断言。两者都 abort 进程(真机表现为启动即闪退)。
    //
    // 注意 VMA_ALLOCATION_CREATE_MAPPED_BIT 走的是 **FLAG_PERSISTENT_MAP**,
    // 它**不**增加 m_MapCount(见 vk_mem_alloc.h 的 InitBlockAllocation /
    // GetMappedData:"m_MapCount != 0 || IsPersistentMap()")。所以持久映射
    // 不占计数、释放时也不需要 unmap —— 只有我们需要显式 vmaMapMemory 时才 +1。
    int vma_map_count = 0;
    // 图像页(G4 替代 L0 裸分配的专用页):整页绑一张 VkImage,不参与桶内切分与 LRU。
    // 生命周期由 allocate_image_page / release_image_page 显式管理。
    bool image_bound = false;
    // 图像页绑的是 VkBuffer 而不是 VkImage(读回缓冲)。释放路径两者一致,
    // 但绑定必须调用正确的 vmaBind{Buffer,Image}Memory。
    bool buffer_bound = false;
    // 子块,按 offset 升序(**不变量**:slots[i].offset < slots[i+1].offset)。
    std::vector<Slot> slots;
    // 整页内存:VMA 绑定态由 VmaAllocationInfo::pMappedData 给出;
    // 纯软件态由下面这块 vector 模拟(可读写,便于单测验证映射)。
    std::uint8_t* host_ptr = nullptr;
    std::vector<std::uint8_t> host_storage;
    // VMA 句柄(纯软件态保持 VK_NULL_HANDLE)。
    VmaAllocation vma_allocation = VK_NULL_HANDLE;

    // 子块 i 的几何起点(64 KiB 粒子)。
    u64 geom(u32 i) const { return static_cast<u64>(i) * ResourceId::kPackGranularity; }
    // 子块 i 的几何终点 = 下一个子块起点(或页尾)。
    u64 geom_end(u32 i) const { return slots[i].offset + slots[i].cap; }
    // 子块 i 的几何容量(到下一个子块起点为止)。
    u64 geom_capacity(u32 i) const { return slots[i].cap; }
  };

  // ------------------------------------------------------------ 按桶

  struct Bucket {
    std::vector<u32> page_idx;  // 桶 → pages 下标(按创建顺序 = LRU 顺序)
    // 粗粒度缓存:桶内最大空闲块大小。释放/切分时标记 dirty,下一次 first-fit
    // 需要时重算 —— 目的是让"桶里根本没有够大的空块"这种常见拒绝走 O(1) 早退。
    u64 max_free = 0;
    bool dirty = true;
  };

  std::vector<Page> pages;
  Bucket buckets[kKindCount];
  u32 next_page_id = 0;
  // 活页计数与活页下标表。墓碑页(page.id == kNoPage)照样留在 pages 里保
  // "page_id == 下标" 的不变量，但热路径**只准**遍历 live_index —— 墓碑页数
  // 会随运行时间无上限增长（每帧一个 staging 图像页），全量扫它等于把帧率
  // 挂在进程运行时长上。
  u64 live_count = 0;
  u64 resident_bytes = 0;
  std::vector<u32> live_index;  // 活页下标（无序；删除用 swap-erase）

  // ------------------------------------------------------------ 配置与状态

  AllocatorConfig cfg{};
  AllocatorHandles handles{};
  bool propagate_frame_index = false;   // 纯软件态恒 false:没有 VMA 可推
  bool frame_index_push_enabled = true; // vmaSetCurrentFrameIndex 的诊断开关
  bool vma_frame_requested = true;      // 上一次 begin_frame 是否真的推给了 VMA
  u64 current_frame = 0;
  u64 logical_id_hi = 0;  // 单调递增的逻辑槽位号(M3)
  u32 budget_kinds = kBudgetAllKinds;
  bool inited = false;

  // ------------------------------------------------------------ VMA(全仓唯一持有者)

  VmaAllocator vma = VK_NULL_HANDLE;
  bool vma_ready = false;
  // 【t52 t19】vmaCalculateStatistics 的 memoryType[]/memoryHeap[] 是**定长数组**
  // (VK_MAX_MEMORY_TYPES / VK_MAX_MEMORY_HEAPS)，必须按设备真实数量只遍历前 N 项。
  // 这两个数在 create_vma() 里从 AllocatorCreateInfo 记下来（0 表示未知 → 不遍历）。
  u32 vma_memory_type_count = 0;
  u32 vma_memory_heap_count = 0;

  // ------------------------------------------------------------ t20:请求审计

  // 在一次**成功**的 vmaAllocateMemory 之后调用，留一条可归因的记录。
  // 必须放在分配之后：memoryTypeIndex 是 VMA 挑完才有的，请求侧的字段则是我们填的。
  void record_audit(u32 page_id, u64 size, const VmaAllocationCreateInfo& aci,
                    const VmaAllocationInfo& info, const char* purpose_,
                    bool device_local_requested, bool needs_cpu_access,
                    const char* explicit_name = nullptr) {
    AllocationAudit a;
    a.size = size;
    a.memory_type_index = info.memoryType;
    a.usage = static_cast<u32>(aci.usage);
    a.required_flags = static_cast<u32>(aci.requiredFlags);
    a.preferred_flags = static_cast<u32>(aci.preferredFlags);
    a.alloc_flags = static_cast<u32>(aci.flags);
    a.heap_index = 0;
    a.purpose = (purpose_ == nullptr) ? "other" : purpose_;
    a.device_local_requested = device_local_requested;
    a.needs_cpu_access = needs_cpu_access;
    // 【t52 t20 修】这条分配到底有没有走专用池？之前审计表只打 type=，看不出 pool。
    // 于是"池有没有生效"只能靠对比 blockBytes 间接猜 —— 而那正是 v2 那轮被骗的方式。
    // 现在把它记下来，审计表逐行可见。
    a.used_pool = (aci.pool != VK_NULL_HANDLE);
    // 实际属性：从物理设备的 memoryTypes 里查，而不是猜。
    a.actual_flags = 0;
    if (vma_type_flags != nullptr && info.memoryType < vma_memory_type_count) {
      a.actual_flags = static_cast<u32>(vma_type_flags[info.memoryType]);
      if (info.memoryType < VK_MAX_MEMORY_TYPES) a.heap_index = vma_type_heaps[info.memoryType];
    }
    if (explicit_name != nullptr && explicit_name[0] != '\0') {
      // 调用方给的名字已经带了 #<page_id>（见 create_page / allocate_image_page 的
      // name_allocation 调用），不再追加，否则会出现 "buffer.Vertex#0#0" 这种重复。
      a.name = explicit_name;
    } else {
      a.name = std::string(a.purpose) + "#" + std::to_string(page_id);
    }
    // 【t52 修泄漏】审计表是纯诊断数据，从不裁剪。原先每帧一次分配 →
    // 每帧一条记录（含 std::string）→ 随运行时长无上限增长。封顶后只保留
    // 前 4096 条（足够覆盖启动期的全部页与交换链），后续分配不再记。
    static constexpr std::size_t kMaxAuditRecords = 4096;
    if (audit.size() < kMaxAuditRecords) {
      audit.push_back(std::move(a));
    }
  }

  // propertyFlags / heapIndex 的缓存（create_vma 里填）。
  VkMemoryPropertyFlags vma_type_flags[VK_MAX_MEMORY_TYPES] = {};
  u32 vma_type_heaps[VK_MAX_MEMORY_TYPES] = {};

  // ------------------------------------------------------------ t20:专用图像池
  //
  // 【为什么需要】VMA 默认按 PreferredBlockSize 建块（GPU_ONLY 默认 256 MB）。
  // t19 实测：block[2] 有 256 MB 的块里只放了 2 次 24,883,200 B（共 47.5 MB）的深度图，
  // 其余 208.5 MB 是空洞 —— 利用率 18.5%。原因是深度图请求 24,883,200 B(≈23.7 MB)，
  // VMA 找不到合适的现成块就按 256 MB 要一块新的。
  //
  // 修法：给图像页**单独一个 pool**，blockSize 压到刚好够（例如 32 MB），
  // 让"每次要一块"变成"块就是需求本身"。同时忽略 buffer/image 粒度约束，
  // 否则 4 KiB 的 granularity 会在块头尾留白。
  VmaPool image_pool = VK_NULL_HANDLE;

  // 【t52 t20 修】建池三条出路（成功/失败/前置条件不满足）都必须留一行日志。
  // 之前这里全静默：`pool=1` 那一轮跑出来 blockBytes/blocks/allocs 与基线逐字节相同、
  // VMA JSON 的 "CustomPools" 是空的，但没有任何一行能区分"池没用上"和"池用了没效果"。
  // 静默降级正是本报告反复批判的模式，埋点自己不能犯。
  bool ensure_image_pool() {
    if (image_pool != VK_NULL_HANDLE) return true;
    if (!vma_ready || vma == VK_NULL_HANDLE) {
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                          "[POOL] 建池失败：VMA 尚未就绪(vma_ready=%d)，回落普通分配",
                          static_cast<int>(vma_ready));
#else
      std::fprintf(stderr, "[POOL] 建池失败：VMA 尚未就绪，回落普通分配\n");
#endif
      return false;
    }
    if (cfg.image_pool_block_size == 0) {
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                          "[POOL] 建池失败：blockSize=0，回落普通分配");
#else
      std::fprintf(stderr, "[POOL] 建池失败：blockSize=0，回落普通分配\n");
#endif
      return false;
    }

    VmaPoolCreateInfo pci{};
    // memoryTypeIndex 必须由我们点名：pool 是"绑定某个内存类型"的，不像 allocation
    // 那样可以靠 requiredFlags 让 VMA 挑。GPU_ONLY 在本机落 Type0（见 t20 报告），
    // 所以这里直接点名 Type0；若设备连 Type0 都没有就退回 0 由 VMA 处理。
    pci.memoryTypeIndex = 0;
    pci.blockSize = cfg.image_pool_block_size;
    pci.minBlockCount = 0;
    // maxBlockCount = 0 ⇒ 无上限（VMA 文档：默认 SIZE_MAX）。这里不人为封顶。
    pci.maxBlockCount = 0;
    pci.priority = 1.0f;
    pci.flags = 0;
    if (cfg.image_pool_ignore_buffer_image_granularity) {
      pci.flags |= VMA_POOL_CREATE_IGNORE_BUFFER_IMAGE_GRANULARITY_BIT;
    }
    const VkResult r = vmaCreatePool(vma, &pci, &image_pool);
    if (r != VK_SUCCESS) {
      image_pool = VK_NULL_HANDLE;
      // 建不出 pool 不算致命：退回原来的"每次 vmaAllocateMemory 自选块"。
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_ERROR, "MagicBlocks",
                          "[POOL] 建池失败 r=%d blockSize=%lluKB memoryTypeIndex=0，回落普通分配",
                          static_cast<int>(r),
                          static_cast<unsigned long long>(cfg.image_pool_block_size / 1024));
#else
      std::fprintf(stderr, "[POOL] 建池失败 r=%d，回落普通分配\n", static_cast<int>(r));
#endif
      return false;
    }
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                        "[POOL] 建池成功 blockSize=%lluKB memoryTypeIndex=0 ignoreGranularity=%d handle=%p",
                        static_cast<unsigned long long>(cfg.image_pool_block_size / 1024),
                        (pci.flags & VMA_POOL_CREATE_IGNORE_BUFFER_IMAGE_GRANULARITY_BIT) ? 1 : 0,
                        reinterpret_cast<void*>(image_pool));
#else
    std::fprintf(stderr, "[POOL] 建池成功 blockSize=%lluKB\n",
                 static_cast<unsigned long long>(cfg.image_pool_block_size / 1024));
#endif
    return true;
  }

  // 【t52 t20】③ 给 GPU_ONLY 分配挑内存类型。
  //
  // 本机没有"纯 DEVICE_LOCAL、CPU 不可见"的类型，GPU_ONLY 必然落在带 HOST_VISIBLE
  // 的类型上。能选的只有 Type0(HOST_COHERENT) 与 Type1(HOST_CACHED)，两者的差别
  // 对 GPU 侧读写是**缓存属性**而非容量。到底哪个更省/更快只能测，所以这里做成可切换。
  //
  // 返回 true 表示"已显式点名"，此时 aci 不再走 requiredFlags 自动挑选。
  bool apply_gpu_only_type(u32 type_index, const VmaAllocationCreateInfo& aci_unused,
                           VmaAllocationCreateInfo* out) const {
    (void)aci_unused;
    if (type_index == 0 || type_index > 2) return false;
    if (type_index == 1 && vma_memory_type_count > 1) {
      out->memoryTypeBits = 1u << 1;
      out->requiredFlags = 0;
      out->preferredFlags = 0;
      return true;
    }
    if (type_index == 2) {
      out->memoryTypeBits = 1u << 0;
      out->requiredFlags = 0;
      out->preferredFlags = 0;
      return true;
    }
    return false;
  }

  // ------------------------------------------------------------ 计数

  resources::AllocatorStats stats{};

  // ------------------------------------------------------------ 小工具

  Page* page_of(u32 page_id) {
    if (page_id >= pages.size()) return nullptr;
    Page& p = pages[page_id];
    return p.id == page_id ? &p : nullptr;
  }
  const Page* page_of(u32 page_id) const {
    if (page_id >= pages.size()) return nullptr;
    const Page& p = pages[page_id];
    return p.id == page_id ? &p : nullptr;
  }

  static bool is_alive(const Slot& s) { return !s.in_free_list; }

  static u64 free_bytes(const Page& p) {
    u64 sum = 0;
    for (u32 i = 0; i < p.slots.size(); ++i) {
      if (p.slots[i].in_free_list) sum += p.geom_capacity(i);
    }
    return sum;
  }

  static u32 free_block_count(const Page& p) {
    u32 n = 0;
    for (const Slot& s : p.slots) {
      if (s.in_free_list) ++n;
    }
    return n;
  }

  static u64 largest_free(const Page& p) {
    u64 best = 0;
    for (u32 i = 0; i < p.slots.size(); ++i) {
      if (p.slots[i].in_free_list) best = (std::max)(best, p.geom_capacity(i));
    }
    return best;
  }

  // 把 slots[idx] 从页内空闲链表里摘掉。O(1)。
  void unlink_free(Page& p, u32 idx) {
    Slot& s = p.slots[idx];
    if (!s.in_free_list) return;
    if (s.prev_free != kNoLink) p.slots[s.prev_free].next_free = s.next_free;
    if (s.next_free != kNoLink) p.slots[s.next_free].prev_free = s.prev_free;
    s.in_free_list = false;
    s.prev_free = kNoLink;
    s.next_free = kNoLink;
    buckets[kind_index(p.kind)].dirty = true;
  }

  // 把 slots[idx] 插回页内空闲链表。页内子块按 offset 升序,左右两根是 idx-1/idx+1
  // 中"同样是空闲块"的那些 → 插入位置 O(1) 确定,这就是 M4 的 O(1) 合并/插入。
  void link_free(Page& p, u32 idx) {
    Slot& s = p.slots[idx];
    s.in_free_list = true;
    s.prev_free = (idx > 0 && p.slots[idx - 1].in_free_list) ? idx - 1 : kNoLink;
    s.next_free =
        (idx + 1 < p.slots.size() && p.slots[idx + 1].in_free_list) ? idx + 1 : kNoLink;
    if (s.prev_free != kNoLink) p.slots[s.prev_free].next_free = idx;
    if (s.next_free != kNoLink) p.slots[s.next_free].prev_free = idx;
    buckets[kind_index(p.kind)].dirty = true;
  }


  // 页内 first-fit:在空闲块里找一个 offset 满足对齐、且余量放得下 envelope 的起点。
  // alignment 已由调用方保证是 64 KiB 的整数倍(≤ 页大小),所以候选起点仍在
  // 本空闲块内。返回命中的子块下标并通过 out_offset 给出起点。
  bool fit_in_page(Page& p, u64 envelope, u64 alignment, u64* out_offset, u32* out_slot) {
    for (u32 i = 0; i < p.slots.size(); ++i) {
      Slot& s = p.slots[i];
      if (!s.in_free_list) continue;
      const u64 start = align_up(s.offset, alignment);
      const u64 pad = start - s.offset;
      const u64 cap = p.geom_capacity(i);
      if (pad <= cap && envelope <= cap - pad) {
        *out_offset = start;
        *out_slot = i;
        return true;
      }
    }
    return false;
  }

  // 在页里切出 offset 处的子块。前提:slots[slot] 是**该起点上的空闲块**
  // (fit_in_page 已保证),且本块几何容量放得下。
  //
  // 统一按"删掉原空闲块 → 重建 [前残段][活块][后残段]"处理。之所以不用
  // "就地改造 + 中间插入"的省事写法:那会让"条目下标 == 64 KiB 几何位置"这条不变量
  // 在中间插入时失效,而页内链表指针全是按条目下标存的 —— 一次手算错就留下野指针,
  // 而且只在 release 之后才炸。重建写法慢一点,但每一步都容易验证。
  void carve(Page& p, u32 slot, u64 offset, u64 size, u64 id) {
    const u64 block_offset = p.slots[slot].offset;
    const u64 block_end = p.geom_end(slot);
    const u64 tail = block_end - offset;  // 从活块起点到本块终点的剩余空间
    const u64 live_cap = align_up(size, ResourceId::kPackGranularity);
    const bool has_front = offset > block_offset;
    const bool has_back = tail > live_cap;
    const u64 front_len = offset - block_offset;
    const u64 back_len = block_end - (offset + live_cap);

    std::vector<Slot> rebuilt;
    rebuilt.reserve(p.slots.size() + 2);
    for (u32 i = 0; i < slot; ++i) rebuilt.push_back(p.slots[i]);
    if (has_front) {
      Slot front;
      front.offset = block_offset;
      front.cap = front_len;
      front.in_free_list = true;
      rebuilt.push_back(front);
    }
    Slot live;
    live.offset = offset;
    live.size = size;
    live.cap = live_cap;
    live.id = id;
    live.in_free_list = false;
    rebuilt.push_back(live);
    if (has_back) {
      Slot back;
      back.offset = offset + live_cap;
      back.cap = back_len;
      back.in_free_list = true;
      rebuilt.push_back(back);
    }
    for (u32 i = slot + 1; i < p.slots.size(); ++i) rebuilt.push_back(p.slots[i]);
    p.slots = std::move(rebuilt);
    rebuild_free_list(p);

    p.bytes_in_use += size;
    p.bytes_reserved += live_cap;
    ++p.live;
    p.idle_frames = 0;
    buckets[kind_index(p.kind)].dirty = true;
  }

  // 全量重建页内空闲链表。页内子块按 offset 升序,所以一趟线性扫描就能把 prev/next
  // 串成严格有序的链 —— 这是"插入/删除后指针一定自洽"的兜底,代价 O(页内条目数)
  // (设备页 ≤ 1024)。合并动作本身仍是常数次操作,M4 的 merge_count 不受影响。
  static void rebuild_free_list(Page& p) {
    u32 prev = kNoLink;
    for (u32 i = 0; i < p.slots.size(); ++i) {
      Slot& s = p.slots[i];
      if (!s.in_free_list) {
        s.prev_free = kNoLink;
        s.next_free = kNoLink;
        continue;
      }
      s.prev_free = prev;
      s.next_free = kNoLink;
      if (prev != kNoLink) p.slots[prev].next_free = i;
      prev = i;
    }
  }

  // 把活子块 slots[idx] 还成空闲块,并与左右相邻空闲块合并。返回合并次数。
  u32 release_slot(Page& p, u32 idx) {
    Slot& s = p.slots[idx];
    p.bytes_in_use -= s.size;
    p.bytes_reserved -= p.geom_capacity(idx);
    --p.live;
    s.id = 0;
    s.size = 0;
    s.in_free_list = true;

    u32 merges = 0;
    // 左并:左邻是空闲块 → 把本块的容量并给左邻,再删掉自己。
    if (idx > 0 && p.slots[idx - 1].in_free_list) {
      p.slots[idx - 1].cap += p.slots[idx].cap;
      p.slots.erase(p.slots.begin() + idx);
      --idx;
      ++merges;
    }
    // 右并:当前块与右邻都是空闲块 → 把右邻容量并进来,再删掉右邻。
    if (idx + 1 < p.slots.size() && p.slots[idx + 1].in_free_list) {
      p.slots[idx].cap += p.slots[idx + 1].cap;
      p.slots.erase(p.slots.begin() + idx + 1);
      ++merges;
    }
    rebuild_free_list(p);
    buckets[kind_index(p.kind)].dirty = true;
    stats.merge_count += merges;
    return merges;
  }

  // ------------------------------------------------------------ 页的物理申请 / 归还(VMA 接触面)

  Status alloc_page_storage(Page* p) {
    p->host_ptr = nullptr;
    p->host_mapped = false;
    p->vma_allocation = VK_NULL_HANDLE;
    if (!vma_ready || vma == VK_NULL_HANDLE) {
      // 纯软件态:std::vector 模拟一整页(单测要验证 Host 页映射可读写)。
      // 计数值**照样** +1 —— vma_alloc_count 是 M5 的硬断言对象,必须能在没有
      // Vulkan 设备的 ctest 里被差分测量。唯一区别:没有真实设备内存。
      if (p->page_kind == resources::PageKind::HostVisible) {
        p->host_storage.assign(static_cast<std::size_t>(p->page_size), 0);
        p->host_ptr = p->host_storage.data();
        p->host_mapped = true;
      }
      // 设备页在 CPU 侧不可见:host_ptr 保持 nullptr(M2 的 Device/Host 页分工)。
      ++stats.vma_alloc_count;
      return Status::Ok_();
    }

    // ---- 真正的 VMA 路径 ----
    VkMemoryRequirements req{};
    req.size = static_cast<VkDeviceSize>(p->page_size);
    req.alignment = ResourceId::kPackGranularity;
    // memoryTypeBits 是「这块资源**允许**落在哪些内存类型」的位图。VMA 拿它和
    // requiredFlags 做交集挑内存类型;填 0 等于「一个都不允许」,VMA 于是必然
    // 返回 VK_ERROR_FEATURE_NOT_PRESENT(任何驱动上都 100% 复现)。
    // 页是后端自造的裸内存,不对应任何 VkBuffer/VkImage,所以「全部内存类型
    // 都允许」,真正的约束交给 requiredFlags。这也是 vmaAllocateMemory 与
    // vmaCreateBuffer(它自己填 req)之间唯一的语义差别。
    req.memoryTypeBits = 0xFFFFFFFFu;

    VmaAllocationCreateInfo aci{};
    if (p->page_kind == resources::PageKind::Device) {
      // 设备页:DEVICE_LOCAL。不开 VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT
      // (spec §6.2-7「不创建 dedicated allocation」):64 MB 页本身也不该独占
      // 一块 VkDeviceMemory。
      //
      // 用 VMA_MEMORY_USAGE_GPU_ONLY 而不是 AUTO_PREFER_DEVICE:AUTO_* 系列要求
      // 分配器建时带上 VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT 等扩展标志,
      // 否则 VMA 直接返回 VK_ERROR_FEATURE_NOT_PRESENT(本机实测 100% 复现,
      // 与 size/alignment/memoryTypeBits 都无关)。传统 usage 值没有这个前提。
      aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
      aci.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    } else {
      // Host 页:HOST_VISIBLE|HOST_COHERENT + MAPPED 常驻(spec §6.2-7)。
      aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
      aci.requiredFlags =
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                  VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    }

    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo info{};
    const VkResult r = vmaAllocateMemory(vma, &req, &aci, &allocation, &info);
    ++stats.vma_alloc_count;  // M5:只有真正调用了 vma* 才 +1
    if (r != VK_SUCCESS) {
      return Status::OOM(fmt_err("vmaAllocateMemory(整页)", r));
    }
    // 【t52 t20】记下这次请求与实际落点（见 AllocationAudit 的注释）。
    // 这里没有局部 device_local 变量：按 page_kind 判断，与上面分支的选择同一口径。
    const bool is_device = (p->page_kind == resources::PageKind::Device);
    record_audit(p->id, p->page_size, aci, info, purpose_of_kind(p->kind), is_device,
                 /*needs_cpu_access=*/!is_device,
                 (std::string("buffer.") + kind_name(p->kind) + "#" + std::to_string(p->id))
                     .c_str());
    p->vma_allocation = allocation;
    // 只有 Host 页要常驻映射;设备页不给 CPU 指针(即使驱动给了 pMappedData)。
    if (p->page_kind == resources::PageKind::HostVisible) {
      p->host_ptr = static_cast<std::uint8_t*>(info.pMappedData);
      p->host_mapped = info.pMappedData != nullptr;
      // MAPPED_BIT = FLAG_PERSISTENT_MAP,**不计入** m_MapCount,这里保持 0。
    }
    return Status::Ok_();
  }

  void free_page_storage(Page* p) {
    if (!vma_ready || vma == VK_NULL_HANDLE) {
      p->host_storage.clear();
      p->host_storage.shrink_to_fit();
      p->host_ptr = nullptr;
      p->host_mapped = false;
      p->vma_map_count = 0;
      ++stats.vma_free_count;
      return;
    }
    if (p->vma_allocation != VK_NULL_HANDLE) {
      // 释放前把还活着的映射**精确**还清:vmaFreeMemory 不会替我们 unmap,
      // 而 VMA 的 unmap 既不幂等、又对残留映射直接 abort。按 vma_map_count
      // 逐次还,一次不多一次不少。
      while (p->vma_map_count > 0) {
        vmaUnmapMemory(vma, p->vma_allocation);
        --p->vma_map_count;
      }
      vmaFreeMemory(vma, p->vma_allocation);
      ++stats.vma_free_count;  // M5:只有真正调用了 vma* 才 +1
    }
    p->vma_allocation = VK_NULL_HANDLE;
    p->host_ptr = nullptr;
    p->host_mapped = false;
    p->vma_map_count = 0;
  }

  // 建一张新页(软件状态 + 物理存储)。**只有 reserve_pages 调它** ——
  // 单资源 allocate 永不进入本函数(M2/M4「大块优先,单资源不触发 VMA」)。
  Status create_page(MemoryKind kind, u32* out_index) {
    Page p;
    p.id = next_page_id++;
    p.kind = kind;
    p.page_kind = resources::page_kind_of(kind);
    p.page_size = (p.page_kind == resources::PageKind::Device) ? cfg.device_page_size
                                                               : cfg.host_page_size;
    p.slot_count = p.page_size / ResourceId::kPackGranularity;
    Slot whole;
    whole.offset = 0;
    whole.cap = p.page_size;
    whole.in_free_list = true;
    p.slots.push_back(whole);
    Status s = alloc_page_storage(&p);
    if (!s.ok()) return s;
    // 【t52 t19】命名：桶页 → "buffer.vertex#3" 这样的名字，进 VMA 的 stats JSON。
    name_allocation(vma, p.vma_allocation,
                    (std::string("buffer.") + kind_name(kind) + "#" + std::to_string(p.id)).c_str());
    pages.push_back(std::move(p));
    const u32 index = static_cast<u32>(pages.size() - 1);
    ++live_count;
    resident_bytes += pages[index].page_size;
    live_index.push_back(index);
    buckets[kind_index(kind)].page_idx.push_back(index);
    buckets[kind_index(kind)].dirty = true;
    stats.page_count = live_page_count();
    // 把页的 (VkDeviceMemory, offset, size) 登记进后端页注册表:
    // VkBuffer/VkImage 只能按「整块内存 + 偏移」绑定,资源层要绑定到子块
    // 就得先拿到页的物理内存句柄。不登记的话,所有设备态路径(纹理上传/
    // 读回、缓冲绑定)都会报 "读回页未登记 VkDeviceMemory"。
    // 软件态 page_memory_handle 返回 false,register 侧自然跳过。
    sync_page_memory(owner, index);
    *out_index = index;
    return Status::Ok_();
  }

  // 物理回收一张页:标记为墓碑(id = kNoPage)但**保留下标**,让
  // "page_id == pages 下标" 这条不变量一直成立(句柄可预测、validate 简单)。
  // L1 的页数量级是几十张,墓碑不会成为问题。
  void drop_page(u32 index) {
    Page& p = pages[index];
    forget_page_memory(index);
    Bucket& b = buckets[kind_index(p.kind)];
    // 墓碑下标必须从桶表摘掉：first_fit() 每次分配都遍历 b.page_idx，
    // 留着墓碑 = 每次分配都扫一遍历史页。
    for (std::size_t k = 0; k < b.page_idx.size(); ++k) {
      if (b.page_idx[k] == index) {
        b.page_idx.erase(b.page_idx.begin() + static_cast<std::ptrdiff_t>(k));
        break;
      }
    }
    // 统计增量扣减（替代原来每帧一次的 recompute_in_use 全量重算）。
    stats.bytes_in_use -= p.bytes_in_use;
    stats.bytes_reserved -= p.bytes_reserved;
    stats.bucket_bytes_in_use[kind_index(p.kind)] -= p.bytes_in_use;
    --live_count;
    resident_bytes -= p.page_size;
    for (std::size_t k = 0; k < live_index.size(); ++k) {
      if (live_index[k] == index) {
        live_index[k] = live_index.back();
        live_index.pop_back();
        break;
      }
    }
    p.id = kNoPage;
    p.slots.clear();
    p.live = 0;
    p.bytes_in_use = 0;
    p.bytes_reserved = 0;
    p.idle_frames = 0;
    p.in_flight = false;
    stats.page_count = live_count;
    b.dirty = true;
  }

  u64 live_page_count() const { return live_count; }
  // 当前活页占用的物理字节总数(预算判定用)。
  u64 resident_page_bytes() const { return resident_bytes; }

  // 「已有」:物理驻留字节(页面整页算)。
  u64 budget_have() const { return resident_page_bytes(); }

  bool budget_ok(MemoryKind k, u64 need_bytes, std::string* msg) const {
    if (!kind_in_range(k)) return true;
    const u32 bit = 1u << kind_index(k);
    if ((budget_kinds & bit) == 0) return true;  // 该桶不参加硬预算
    if (cfg.memory_budget == 0) return true;     // 未提供预算 → 不检查(与 DeviceCaps 同义)
    const u64 have = budget_have();
    if (have + need_bytes <= cfg.memory_budget) return true;
    if (msg) *msg = budget_message(k, need_bytes, have + need_bytes, have, cfg.memory_budget);
    return false;
  }

  // 桶内 first-fit。返回命中的 {页下标, 子块下标, offset};失败返回 false。
  bool first_fit(MemoryKind kind, u64 envelope, u64 alignment, u32* out_page_idx, u32* out_slot,
                 u64* out_offset) {
    // 粗粒度早退:桶内最大空闲块都放不下 → 直接 O(1) 拒绝(缓存失效时才重算)。
    if (bucket_max_free(kind) < envelope) return false;
    Bucket& b = buckets[kind_index(kind)];
    for (u32 k = 0; k < b.page_idx.size(); ++k) {
      const u32 pi = b.page_idx[k];
      if (pi == kNoPage) continue;
      Page& p = pages[pi];
      u64 off = 0;
      u32 slot = kNoLink;
      if (fit_in_page(p, envelope, alignment, &off, &slot)) {
        *out_page_idx = pi;
        *out_slot = slot;
        *out_offset = off;
        return true;
      }
    }
    return false;
  }

  // 桶内最大空闲块(需要时重算并缓存)。
  u64 bucket_max_free(MemoryKind kind) {
    Bucket& b = buckets[kind_index(kind)];
    if (!b.dirty) return b.max_free;
    u64 best = 0;
    for (u32 pi : b.page_idx) {
      if (pi == kNoPage) continue;
      best = (std::max)(best, largest_free(pages[pi]));
    }
    b.max_free = best;
    b.dirty = false;
    return best;
  }

  // 从统计的"当前占用"字段按实测重算(validate 与 stats 都依赖它保持自洽)。
  void recompute_in_use() {
    u64 in_use = 0;
    u64 reserved = 0;
    u64 bucket_in_use[kKindCount] = {};
    for (const Page& p : pages) {
      if (p.id == kNoPage) continue;
      in_use += p.bytes_in_use;
      reserved += p.bytes_reserved;
      bucket_in_use[kind_index(p.kind)] += p.bytes_in_use;
    }
    stats.bytes_in_use = in_use;
    stats.bytes_reserved = reserved;
    for (u32 i = 0; i < kKindCount; ++i) stats.bucket_bytes_in_use[i] = bucket_in_use[i];
    stats.page_count = live_page_count();
  }

  // ------------------------------------------------------------ VMA 初始化

  Status init_vma() {
    if (handles.device == 0) {
      // 纯软件态:没有 VMA 可建。**这不是降级**,而是单测形态(见头文件注释)。
      vma_ready = false;
      propagate_frame_index = false;
      return Status::Ok_();
    }

    VmaAllocatorCreateInfo aci{};
    aci.vulkanApiVersion = VK_API_VERSION_1_1;
    aci.instance = reinterpret_cast<VkInstance>(handles.instance);
    aci.physicalDevice = reinterpret_cast<VkPhysicalDevice>(handles.physical_device);
    aci.device = reinterpret_cast<VkDevice>(handles.device);
    // spec §6.2-7「不建 dedicated allocation」:显式关掉 KHR_dedicated_allocation,
    // 而不是指望"扩展没探测到" —— 后者是环境相关的偶然,不是保证。
    aci.flags = VMA_ALLOCATOR_CREATE_KHR_DEDICATED_ALLOCATION_BIT;
    // spec §6.2-7:bufferDeviceAddress 只在**设备真的启用了该特性**时才打开。
    //
    // 曾经的写法是"物理设备支持就置 VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT",
    // 这是错的:VMA 一旦看到这个 flag,就会给**每一次** vkAllocateMemory 挂上
    // VkMemoryAllocateFlagsInfo{ VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT },
    // 而逻辑设备创建时并没有启用 bufferDeviceAddress(实例请求的是 API 1.1,
    // 该特性要么靠 1.2 核心、要么靠显式启用 VK_KHR_buffer_device_address 扩展),
    // 于是校验层每次分配都报:
    //   VUID-VkMemoryAllocateFlagsInfo-flags-parameter
    //   VUID-VkMemoryAllocateInfo-flags-03331 (bufferDeviceAddress feature is not enabled)
    // "物理设备支持" ≠ "本设备启用了"。两者必须一致,否则就是永久刷屏的校验错误。
    //
    // 现在这一段**不置位**:设备侧没有启用该特性,分配侧就不该用它的 flag。
    // 要真正用上 bda(为 buffer reference 提速),得先在
    // vulkan_render_device.cpp 里把特性连同 VK_KHR_buffer_device_address 扩展
    // 一起启用,再把开关传进来 —— 两边必须成对修改。
    // (曾尝试直接在设备创建里塞 pNext 链启用,导致 vkCreateDevice 后 SEH
    //  0xc0000005,已回退;那需要配合 API 版本升级单独验证,不属于本次范围。)
    // API 版本仍是 1.1:见上面的 aci.vulkanApiVersion 注释。
    // Android 的 libvulkan.so 只导出 Vulkan **1.0** 符号：vkGetPhysicalDeviceFeatures2、
    // vkGetBufferMemoryRequirements2、vkBindBufferMemory2 等 1.1 核心函数在链接期是
    // undefined symbol。VMA 3.5.0 的 VMA_DYNAMIC_VULKAN_FUNCTIONS 默认为 1，但它要求
    // 调用方**显式填 pVulkanFunctions**——不填就不会走函数指针，仍是直连链接符号。
    // 所以这里用 loader 的 vkGetInstanceProcAddr / vkGetDeviceProcAddr 把 1.1 那几项
    // 从函数表里解析出来。Windows 上不需要（loader 直接导出 1.1 符号）。
    VmaVulkanFunctions vma_funcs{};
#if defined(__ANDROID__)
    vma_funcs.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    vma_funcs.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    aci.pVulkanFunctions = &vma_funcs;
#else
    (void)vma_funcs;
#endif

    const VkResult r = vmaCreateAllocator(&aci, &vma);
    if (r != VK_SUCCESS) {
      vma = VK_NULL_HANDLE;
      vma_ready = false;
      // 硬失败:绝不退化成"每个资源一次裸 vkAllocateMemory"(G4 的唯一内存路径)。
      return Status::InitFailed(fmt_err("vmaCreateAllocator", r));
    }
    vma_ready = true;
    // 【t52 t19/t20】记下设备真实的 memoryType/memoryHeap 数量与逐类型的 propertyFlags。
    //
    // 【不能用 aci.pVulkanFunctions 去查】它指向的是本函数栈上的 vma_funcs，
    // 生命周期只到 vmaCreateAllocator 返回为止；此后再经这个指针回调就是**悬空**。
    // 曾经那样写，结果 vkGetPhysicalDeviceMemoryProperties 根本没被调到，
    // vma_type_flags 全 0，审计表里每一行都印成 actual=0x0[0] —— 一个假的证据。
    // 现在直接从 loader 拿：Android 上 VMA 本身就是这么解析 1.1 符号的，语义一致；
    // 桌面端 vkGetPhysicalDeviceMemoryProperties 是直连符号。
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(
        reinterpret_cast<VkPhysicalDevice>(handles.physical_device), &mp);
    vma_memory_type_count = mp.memoryTypeCount;
    vma_memory_heap_count = mp.memoryHeapCount;
    for (u32 i = 0; i < mp.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
      vma_type_flags[i] = mp.memoryTypes[i].propertyFlags;
      vma_type_heaps[i] = mp.memoryTypes[i].heapIndex;
    }
    propagate_frame_index = cfg.propagate_frame_index_to_vma;
    return Status::Ok_();
  }
};

// ============================================================================
// 构造 / 析构
// ============================================================================

VulkanPagingAllocator::VulkanPagingAllocator() : impl_(std::make_unique<Impl>()) {
  impl_->owner = this;
}

VulkanPagingAllocator::VulkanPagingAllocator(const AllocatorConfig& config)
    : impl_(std::make_unique<Impl>()) {
  impl_->cfg = config;
  impl_->owner = this;
}

VulkanPagingAllocator::VulkanPagingAllocator(const AllocatorHandles& handles)
    : impl_(std::make_unique<Impl>()) {
  impl_->handles = handles;
  impl_->owner = this;
}

VulkanPagingAllocator::VulkanPagingAllocator(const AllocatorHandles& handles,
                                             const AllocatorConfig& config)
    : impl_(std::make_unique<Impl>()) {
  impl_->handles = handles;
  impl_->cfg = apply_t20_flags(config);
  impl_->owner = this;
}

VulkanPagingAllocator::~VulkanPagingAllocator() {
  if (!impl_) return;
  // 【t52 t19】先打一份"归还前"的账本：它应当与最后一次 log_vma_stats 一致，
  // 若不一致说明中间漏了埋点或有人绕开本分配器分配过。
  log_vma_stats("dtor-before-free");
  // 逐页把物理存储还掉(纯软件态对应 vector 释放,绑定态对应 vmaFreeMemory),
  // 再销毁 VmaAllocator。顺序反了会让页还回去时 VmaAllocator 已不存在。
  for (Impl::Page& p : impl_->pages) {
    if (p.id == kNoPage) continue;
    impl_->free_page_storage(&p);
  }
  impl_->pages.clear();
  // 【t52 t19】再打一份"全部归还后"的账本：blockBytes 归零 = VMA 真的把
  // VkDeviceMemory 还给驱动了；仍有残留就是本分配器有页没还（漏还）的铁证。
  log_vma_stats("dtor-after-free");
  if (impl_->vma_ready && impl_->vma != VK_NULL_HANDLE) {
    vmaDestroyAllocator(impl_->vma);
    impl_->vma = VK_NULL_HANDLE;
    impl_->vma_ready = false;
  }
}

// ============================================================================
// init:校验配置 → 建 VMA → 首组预取
// ============================================================================

device::Status VulkanPagingAllocator::init() {
  Impl& m = *impl_;

  // ---- 配置校验(D8:非法配置立刻报错,不"尽量跑") ----
  for (u64 size : {m.cfg.device_page_size, m.cfg.host_page_size}) {
    if (size == 0) return Status::Invalid("分配器:页大小不能为 0");
    if (size % ResourceId::kPackGranularity != 0) {
      return Status::Invalid("分配器:页大小必须是 64 KiB 的整数倍,得到 " + std::to_string(size));
    }
    if (size / ResourceId::kPackGranularity > kMaxSlotsPerPage) {
      return Status::Invalid("分配器:页内 64 KiB 槽位数超过 " + std::to_string(kMaxSlotsPerPage) +
                             ",得到 " + std::to_string(size / ResourceId::kPackGranularity));
    }
  }
  if (m.inited) return Status::Ok_();

  // ---- VMA ----
  Status s = m.init_vma();
  if (!s.ok()) return s;
  m.inited = true;

  // ---- 首组预取(spec §6.2 第 1 条:启动时按预算预留首组大页) ----
  if (m.cfg.initial_pages_per_kind > 0) {
    for (u32 k = 0; k < kKindCount; ++k) {
      s = reserve_pages(static_cast<MemoryKind>(k), m.cfg.initial_pages_per_kind);
      if (!s.ok()) return s;
    }
  }
  return Status::Ok_();
}

// ============================================================================
// allocate / free(M2 / M3 / M6)
// ============================================================================

device::Result<resources::AllocResult> VulkanPagingAllocator::allocate(MemoryKind kind, u64 size,
                                                                       u64 align) {
  Impl& m = *impl_;

  // ---- 参数校验 ----
  if (!kind_in_range(kind)) {
    return Status::Invalid("allocate: 非法 MemoryKind");
  }
  if (size == 0) return Status::Invalid("allocate: size 必须 > 0");
  if (!is_power_of_two(align)) {
    // D8 / memory.h 契约:align 必须是 2 的幂且 >= 1,不满足直接报错而非"尽力对齐"。
    return Status::Invalid("allocate: align 必须是 2 的幂且 >= 1,得到 " + std::to_string(align));
  }

  // ---- 对齐铁律(rulings 裁定 3) ----
  // 实际对齐 = max(调用方 align, kPackGranularity)。这**不是**可选的优化:
  // 命令流的 pack() 要求 offset % 64 KiB == 0,放松对齐会让它在运行期静默失败。
  // 同时也不允许超过页大小(那会让槽位粒度失效)。
  const u64 page_bytes = m.cfg.device_page_size;  // 兜底上界;真正判定见下
  const u64 kind_page_bytes =
      resources::page_kind_of(kind) == resources::PageKind::Device ? m.cfg.device_page_size
                                                                  : m.cfg.host_page_size;
  const u64 k64 = ResourceId::kPackGranularity;
  u64 effective_align = (std::max)(align, k64);
  if (effective_align > kind_page_bytes) {
    return Status::Invalid("allocate: 对齐 " + std::to_string(align) + " 超过页大小 " +
                           std::to_string(kind_page_bytes) + "(需要/已有/预算不适用,属参数错误)");
  }
  (void)page_bytes;

  // 子块占用的几何区间是 align_up(size, 64 KiB):粒度对齐的代价(裁到 rulings 裁定 3)。
  const u64 envelope = align_up(size, k64);
  if (envelope > kind_page_bytes) {
    // 单资源比一整页还大:在「分页 + 偏移子分配」模型下无法表达
    // (spec M2:资源全部从内存页切偏移)。这是明确的 Unsupported,不是静默降级。
    return Status::Unsupported("allocate: 单资源需要 " + std::to_string(envelope) +
                               " 字节的 64 KiB 槽位,超过整页大小 " +
                               std::to_string(kind_page_bytes) + " 字节(不允许单资源独占 VMA 分配)");
  }

  // ---- 预算(M6):先判定再动手,避免"先分配后失败"的半成品 ----
  std::string msg;
  if (!m.budget_ok(kind, 0, &msg)) {
    return Status::OOM(msg);
  }

  // ---- 桶内 first-fit(热路径:只动空闲链表,绝不触发 VMA) ----
  u32 page_idx = kNoPage;
  u32 slot = kNoLink;
  u64 offset = 0;
  if (!m.first_fit(kind, envelope, effective_align, &page_idx, &slot, &offset)) {
    // 桶里没有能装下的空块。**不**在这里向 VMA 要页(M2/M4「大块优先,单资源永不
    // 直接触发 VMA」):由上层用 reserve_pages() 一次性整页预取。
    // 报错里带上"需要/已有/预算",与预算错误同一个诊断口径。
    const u64 have = m.budget_have();
    return Status::OOM(std::string("内存不足: 需要 ") + std::to_string(size) + " 字节(需 " +
                       std::to_string(envelope) + " 字节 64 KiB 槽位);已有 " +
                       std::to_string(have) + " 字节;预算 " +
                       std::to_string(m.cfg.memory_budget) + " 字节 [桶 " + kind_name(kind) +
                       "];当前页无空位 —— 请先 reserve_pages() 预取整页");
  }

  Impl::Page& page = m.pages[page_idx];
  const u64 id = m.logical_id_hi++;
  m.carve(page, slot, offset, size, id);

  // ---- 统计 ----
  ++m.stats.allocation_count;
  ++m.stats.bucket_alloc_count[kind_index(kind)];
  m.stats.bytes_in_use += size;
  m.stats.bytes_reserved += envelope;
  m.stats.bucket_bytes_in_use[kind_index(kind)] += size;

  resources::AllocResult out;
  out.id.page_id = page.id;
  out.id.offset = static_cast<u32>(offset);
  out.id.size = size;
  out.id.id = id;
  // Host 页 MAPPED 常驻 → 给出可直接写的首址;设备页 CPU 不可见 → nullptr(不算失败)。
  out.mapped = page.host_ptr != nullptr
                   ? static_cast<void*>(page.host_ptr + offset)
                   : nullptr;
  return out;
}

device::Status VulkanPagingAllocator::free(const ResourceId& id) {
  Impl& m = *impl_;

  // 句柄非法 / 已释放 / 不属于本分配器 → InvalidArgument(显式报错,不静默忽略)。
  if (!id.valid()) return Status::Invalid("free: 句柄非法(page_id/size 无效)");
  Impl::Page* page = m.page_of(id.page_id);
  if (page == nullptr) {
    return Status::Invalid("free: 页 " + std::to_string(id.page_id) + " 不存在(已回收或不属于本分配器)");
  }
  for (u32 i = 0; i < page->slots.size(); ++i) {
    const Impl::Slot& s = page->slots[i];
    // 命中条件:同一 offset 的**活块**且 id/size 全等 —— 用 id 做一致性校验(M3)。
    if (!s.in_free_list && s.offset == id.offset && s.id == id.id && s.size == id.size) {
      // release_slot 会按 geom_capacity(i) 从 page->bytes_reserved 扣减，
      // 所以先把同一份容量取出来，同步扣全局统计（O(1)，不再全量重算）。
      const u64 released_cap = s.cap;
      m.release_slot(*page, i);
      ++m.stats.free_count;
      m.stats.bytes_in_use -= id.size;
      m.stats.bytes_reserved -= released_cap;
      m.stats.bucket_bytes_in_use[kind_index(page->kind)] -= id.size;
      return Status::Ok_();
    }
  }
  return Status::Invalid("free: 页 " + std::to_string(id.page_id) + " 上找不到活子块 offset=" +
                         std::to_string(id.offset) + " id=" + std::to_string(id.id) +
                         "(可能已释放)");
}

// ============================================================================
// 映射(mapped_ptr / map_page / unmap_page)
// ============================================================================

void* VulkanPagingAllocator::mapped_ptr(const ResourceId& id, u64 offset) const {
  const Impl& m = *impl_;
  const Impl::Page* page = m.page_of(id.page_id);
  if (page == nullptr || page->host_ptr == nullptr) return nullptr;
  // 越界一律 nullptr(D8:不给"差不多能用"的越界指针)。
  if (offset >= id.size) return nullptr;
  return const_cast<std::uint8_t*>(page->host_ptr) + id.offset + offset;
}

void* VulkanPagingAllocator::map_page(u32 page_id) {
  Impl& m = *impl_;
  Impl::Page* page = m.page_of(page_id);
  if (page == nullptr) return nullptr;
  // Host 页 MAPPED 常驻 → 直接给整页首址;设备页 CPU 不可见 → nullptr。
  if (page->host_ptr != nullptr) return page->host_ptr;
  if (page->page_kind != resources::PageKind::HostVisible) return nullptr;
  if (!m.vma_ready || m.vma == VK_NULL_HANDLE || page->vma_allocation == VK_NULL_HANDLE) {
    return nullptr;
  }
  // 走到这里说明 Host 页建的时候没拿到常驻映射(不该发生,但别硬断言崩溃)。
  void* mapped = nullptr;
  if (vmaMapMemory(m.vma, page->vma_allocation, &mapped) != VK_SUCCESS) return nullptr;
  page->host_ptr = static_cast<std::uint8_t*>(mapped);
  page->host_mapped = mapped != nullptr;
  if (mapped != nullptr) ++page->vma_map_count;
  return mapped;
}

device::Status VulkanPagingAllocator::unmap_page(u32 page_id) {
  Impl& m = *impl_;
  Impl::Page* page = m.page_of(page_id);
  if (page == nullptr) return Status::Invalid("unmap_page: 页不存在");
  // 常驻映射(MAPPED_BIT / 纯软件态)没有对应的 unmap,属幂等成功。
  if (!m.vma_ready || m.vma == VK_NULL_HANDLE) return Status::Ok_();
  if (page->vma_allocation == VK_NULL_HANDLE) return Status::Ok_();
  if (!page->host_mapped) return Status::Ok_();
  // 只还我们 vmaMapMemory 出来的那一次。持久映射(MAPPED_BIT)不进 m_MapCount,
  // 计数为 0 时不能调 vmaUnmapMemory —— 那会减一个不存在的映射并断言。
  if (page->vma_map_count <= 0) return Status::Ok_();
  vmaUnmapMemory(m.vma, page->vma_allocation);
  --page->vma_map_count;
  page->host_ptr = nullptr;
  page->host_mapped = false;
  return Status::Ok_();
}

// ============================================================================
// 页管理(reserve_pages / page_count / page_size / page_desc)
// ============================================================================

device::Status VulkanPagingAllocator::reserve_pages(MemoryKind kind, u32 count) {
  Impl& m = *impl_;
  if (!kind_in_range(kind)) return Status::Invalid("reserve_pages: 非法 MemoryKind");
  if (count > kMaxPagesPerReserve) {
    return Status::Invalid("reserve_pages: 单次页数上限 " + std::to_string(kMaxPagesPerReserve) +
                           ",得到 " + std::to_string(count));
  }
  if (count == 0) return Status::Ok_();

  // 页大小在配置校验里已保证是 64 KiB 的正整数倍;这里再算一次预算。
  const u64 per_page = resources::page_kind_of(kind) == resources::PageKind::Device
                           ? m.cfg.device_page_size
                           : m.cfg.host_page_size;
  const u64 need = per_page * static_cast<u64>(count);
  std::string msg;
  if (!m.budget_ok(kind, need, &msg)) {
    return Status::OOM(msg);
  }

  // 串行建页:中途失败就把本次已建的页回滚,不留半成品(spec D8)。
  std::vector<u32> created;
  created.reserve(count);
  for (u32 i = 0; i < count; ++i) {
    u32 idx = kNoPage;
    Status s = m.create_page(kind, &idx);
    if (!s.ok()) {
      for (u32 back : created) {
        m.free_page_storage(&m.pages[back]);
        m.drop_page(back);
        m.stats.vma_alloc_count = m.stats.vma_alloc_count;  // 建页时已计入;回滚不再减
      }
      return s;
    }
    created.push_back(idx);
  }
  // 建页只增加活页计数与 resident_bytes（两者在 create_page 里已增量维护），
  // bytes_in_use / bytes_reserved 不受影响；这里**不能**再调 recompute_in_use()，
  // 它是对全部页的全量重算——而生产路径每帧都会 reserve 一张 staging 页。
  return Status::Ok_();
}

u32 VulkanPagingAllocator::page_count(MemoryKind kind) const {
  if (!kind_in_range(kind)) return 0;
  const Impl& m = *impl_;
  u32 n = 0;
  for (u32 pi : m.buckets[kind_index(kind)].page_idx) {
    if (pi != kNoPage && m.pages[pi].id != kNoPage) ++n;
  }
  return n;
}

u64 VulkanPagingAllocator::page_size(MemoryKind kind) const {
  if (!kind_in_range(kind)) return 0;
  const Impl& m = *impl_;
  return resources::page_kind_of(kind) == resources::PageKind::Device ? m.cfg.device_page_size
                                                                      : m.cfg.host_page_size;
}

bool VulkanPagingAllocator::page_desc(u32 page_id, resources::PageDesc* out) const {
  if (out == nullptr) return false;
  const Impl& m = *impl_;
  const Impl::Page* page = m.page_of(page_id);
  if (page == nullptr) return false;  // 页不存在时 out 保持不变
  resources::PageDesc d;
  d.page_id = page->id;
  d.kind = page->page_kind;
  d.page_size = page->page_size;
  d.bytes_in_use = page->bytes_in_use;
  d.bytes_reserved = page->bytes_reserved;
  d.live_allocations = page->live;
  d.free_block_count = Impl::free_block_count(*page);
  d.idle_frames = page->idle_frames;
  d.in_flight = page->in_flight;
  *out = d;
  return true;
}

// ============================================================================
// 帧边界(M4 / spec §6.2-5)
// ============================================================================

void VulkanPagingAllocator::begin_frame(u64 frame_index) {
  Impl& m = *impl_;
  m.current_frame = frame_index;

  // spec §6.2 第 5 条:把帧号推给 VMA,让它自己的延迟释放与引擎帧边界一致。
  // 纯软件态 / 诊断开关关闭时不推(页面空置计数照常推进)。
  m.vma_frame_requested = false;
  if (m.propagate_frame_index && m.frame_index_push_enabled && m.vma_ready &&
      m.vma != VK_NULL_HANDLE) {
    vmaSetCurrentFrameIndex(m.vma, static_cast<std::uint32_t>(frame_index));
    m.vma_frame_requested = true;
  }

  // 推进页空置计数:完全空置的页 +1 帧,被使用的页清零。
  for (u32 idx : m.live_index) {
    Impl::Page& p = m.pages[idx];
    const bool idle = p.live == 0 && Impl::free_bytes(p) >= p.page_size;
    p.idle_frames = idle ? (p.idle_frames + 1) : 0;
  }

  // 帧边界顺手做一次整页 LRU 回收;失败不打断渲染(下一帧还会重试),
  // 但一定要报 —— 这里没有返回值,所以只在 trim() 里返回错误。
  (void)trim();
}

void VulkanPagingAllocator::set_page_in_flight(u32 page_id, bool in_flight) {
  Impl& m = *impl_;
  Impl::Page* page = m.page_of(page_id);
  if (page == nullptr) return;  // 页不存在:与"已回收"等价,不算错误
  page->in_flight = in_flight;
}

u32 VulkanPagingAllocator::page_idle_frames() const {
  return static_cast<u32>(impl_->cfg.page_idle_frames);
}

device::Status VulkanPagingAllocator::trim() {
  Impl& m = *impl_;
  // 整页 LRU(M6:不做页内碎片整理):空置满 cfg.page_idle_frames 帧、
  // 无在途帧引用 → 整页退回 VMA(vma_free_count / evict_count 各 +1)。
  const u64 threshold = m.cfg.page_idle_frames;
  u32 evicted = 0;
  // 只遍历活页：墓碑页可能比活页多几百倍，全量扫它就是把帧率绑在进程运行时长上。
  for (std::size_t k = 0; k < m.live_index.size();) {
    const u32 i = m.live_index[k];
    Impl::Page& p = m.pages[i];
    if (p.live != 0) { ++k; continue; }                       // 还有活子块:不能退
    if (p.in_flight) { ++k; continue; }                       // 有在途帧引用:不能退(M4 硬条件)
    if (Impl::free_bytes(p) < p.page_size) { ++k; continue; } // 碎片没满(理论上不会出现)
    if (p.idle_frames < threshold) { ++k; continue; }         // 空置还不够久
    m.free_page_storage(&p);
    m.drop_page(i);  // drop_page 会把 i 从 live_index 里 swap-erase 掉
    ++m.stats.vma_free_count;  // 与 free_page_storage 的计数一致(纯软件态/绑定态都走这条)
    ++m.stats.evict_count;
    ++evicted;
    // 不 ++k：swap-erase 把末元素搬到了 k 位置，要重新检查它
  }
  // 上面 free_page_storage 在绑定态已经 +1 了 vma_free_count;纯软件态也 +1。
  // 这里再 +1 会把每次淘汰记成两次 —— 于是把多记的那一份扣回来,
  // 保证「一次淘汰 = vma_free_count +1」(plans-l1 §6 PageEvictionAfterIdle 断言)。
  if (evicted > 0) {
    m.stats.vma_free_count -= evicted;
  }
  return Status::Ok_();
}

// ============================================================================
// 预算 / 统计 / 自检
// ============================================================================

resources::AllocatorStats VulkanPagingAllocator::stats() const {
  resources::AllocatorStats s = impl_->stats;
  // 让"当前占用"字段永远是实测值,而不是维护出来的累计值:
  // 这样 validate() 里的「统计与实测一致」才真的在验证东西。
  const Impl& m = *impl_;
  s.page_count = m.live_page_count();
  s.memory_budget = m.cfg.memory_budget;
  return s;
}

void VulkanPagingAllocator::reset_counters() {
  // 清零**累计**计数(差分断言的起点),不改变当前占用。
  // M5 的断言形态是「取两次 stats 求差」,所以这里只需保证 vma_* / merge / evict /
  // allocation / free / bucket_alloc 这些单调计数归零即可。
  Impl& m = *impl_;
  m.stats.vma_alloc_count = 0;
  m.stats.vma_free_count = 0;
  m.stats.allocation_count = 0;
  m.stats.free_count = 0;
  m.stats.merge_count = 0;
  m.stats.evict_count = 0;
  for (u32 i = 0; i < kKindCount; ++i) m.stats.bucket_alloc_count[i] = 0;
  m.recompute_in_use();
}

u64 VulkanPagingAllocator::memory_budget() const { return impl_->cfg.memory_budget; }

void VulkanPagingAllocator::set_memory_budget(u64 bytes) { impl_->cfg.memory_budget = bytes; }

u32 VulkanPagingAllocator::require_budget_check() const { return impl_->budget_kinds; }

device::Status VulkanPagingAllocator::validate() const {
  const Impl& m = *impl_;

  // ---- 1. 页 id 与下标一致(保留下标的不变量) + 页内几何 ----
  for (u32 i = 0; i < m.pages.size(); ++i) {
    const Impl::Page& p = m.pages[i];
    if (p.id == kNoPage) continue;
    if (p.id != i) {
      return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 的下标是 " +
                             std::to_string(i) + ",违反 page_id == pages 下标 不变量");
    }
    if (p.image_bound || p.buffer_bound) {
      // 【t23 修】专用页(图像/读回缓冲)不切 64 KiB 槽位:
      // allocate_image_page 明确写 `p.slot_count = 0;  // 不切槽位`
      // (见该函数),[image_bound] 页整块绑一张 VkImage,slots 也清空。
      // 而下面原有的几何检查**无条件**要求 slot_count != 0 且子块从 0 开始、
      // 首尾相接覆盖整页 —— 对专用页根本无从谈起。
      //
      // 后果(实测):readback_rgba8 / create_offscreen_target 都会建图像页,
      // 于是**任何一次读回之后** allocator->validate() 恒返回
      // "页 N 槽位数非法"。validate() 是"分配器账本自洽"的权威判据,
      // 它恒假等于判据失效 —— 所有在 readback 之后做的账本校验全部失真。
      // 既有用例从没在 readback 之后调 validate(),所以一直没暴露。
      //
      // 这里只豁免**槽位几何**这一段;页 id/下标不变量、页大小、预算等
      // 其余检查对专用页照做,不是"整个页跳过校验"。
      if (p.slot_count != 0 || !p.slots.empty()) {
        return Status::Invalid("validate: 专用页 " + std::to_string(p.id) +
                               " 不该有槽位几何(slot_count=" +
                               std::to_string(p.slot_count) + ", slots=" +
                               std::to_string(p.slots.size()) + ")");
      }
      if (p.page_size == 0) {
        return Status::Invalid("validate: 专用页 " + std::to_string(p.id) + " 页大小为 0");
      }
      continue;
    }
    if (p.slot_count == 0 || p.slot_count > kMaxSlotsPerPage) {
      return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 槽位数非法");
    }
    // 子块严格按 offset 升序、互不重叠、且都在页内。
    u64 prev_end = 0;
    u64 reserved = 0;
    u64 in_use = 0;
    u32 live = 0;
    for (u32 k = 0; k < p.slots.size(); ++k) {
      const Impl::Slot& s = p.slots[k];
      // 子块必须从 64 KiB 边界开始 —— 这是 rulings 裁定 3 的硬约束。
      if (!s.in_free_list && k == 0 && s.offset != 0) {
        return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 首个子块不从 0 开始");
      }
      if ((s.offset % ResourceId::kPackGranularity) != 0) {
        return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 子块 " +
                               std::to_string(k) + " 的 offset " + std::to_string(s.offset) +
                               " 未按 64 KiB 对齐");
      }
      // 子块按 offset 升序、互不重叠、首尾相接地覆盖整页(容量 = 到下一个子块起点)。
      if (s.offset != prev_end) {
        return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 子块 " +
                               std::to_string(k) + " 的 offset " + std::to_string(s.offset) +
                               " 与前一个子块终点 " + std::to_string(prev_end) + " 不连续");
      }
      if (s.cap == 0 || s.offset + s.cap > p.page_size) {
        return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 子块容量越界");
      }
      if (s.in_free_list) {
        if (s.size != 0) {
          return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 空闲块携带了非零 size");
        }
      } else {
        // 活块真实字节数落在 (上一槽位容量, 64 KiB 粒度的本槽容量] 之内。
        if (s.size == 0 || s.size > s.cap) {
          return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 活子块 size " +
                                 std::to_string(s.size) + " 超过容量 " + std::to_string(s.cap));
        }
        in_use += s.size;
        reserved += s.cap;
        ++live;
      }
      prev_end = s.offset + s.cap;
    }
    if (prev_end != p.page_size) {
      return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 子块未覆盖整页");
    }
    if (in_use != p.bytes_in_use) {
      return Status::Invalid("validate: 页 " + std::to_string(p.id) + " bytes_in_use 记账 " +
                             std::to_string(p.bytes_in_use) + " != 实测 " + std::to_string(in_use));
    }
    if (reserved != p.bytes_reserved) {
      return Status::Invalid("validate: 页 " + std::to_string(p.id) + " bytes_reserved 记账 " +
                             std::to_string(p.bytes_reserved) + " != 实测 " + std::to_string(reserved));
    }
    if (live != p.live) {
      return Status::Invalid("validate: 页 " + std::to_string(p.id) + " live 记账 " +
                             std::to_string(p.live) + " != 实测 " + std::to_string(live));
    }

    // ---- 2. 页内空闲链表与子块数组互相自洽 ----
    // 链表必须按 offset 升序、且恰好覆盖"in_free_list == true"的那些子块。
    u32 chain_len = 0;
    u64 last_offset = 0;
    bool first = true;
    u32 cur = kNoLink;
    // 找链表头:prev_free == kNoLink 的空闲块。
    for (u32 k = 0; k < p.slots.size(); ++k) {
      if (p.slots[k].in_free_list && p.slots[k].prev_free == kNoLink) {
        cur = k;
        break;
      }
    }
    while (cur != kNoLink) {
      if (cur >= p.slots.size()) return Status::Invalid("validate: 空闲链表指针越界");
      const Impl::Slot& s = p.slots[cur];
      if (!s.in_free_list) return Status::Invalid("validate: 空闲链表指向了活子块");
      if (!first && s.offset <= last_offset) {
        return Status::Invalid("validate: 空闲链表未按 offset 升序");
      }
      first = false;
      last_offset = s.offset;
      cur = s.next_free;
      if (++chain_len > p.slots.size()) {
        return Status::Invalid("validate: 空闲链表成环");
      }
    }
    u32 expect_len = Impl::free_block_count(p);
    if (chain_len != expect_len) {
      return Status::Invalid("validate: 页 " + std::to_string(p.id) + " 空闲链表长度 " +
                             std::to_string(chain_len) + " != 空闲块数 " + std::to_string(expect_len));
    }
  }

  // ---- 3. 桶 → 页的索引自洽 ----
  for (u32 k = 0; k < kKindCount; ++k) {
    for (u32 pi : m.buckets[k].page_idx) {
      if (pi == kNoPage) continue;
      if (pi >= m.pages.size()) return Status::Invalid("validate: 桶索引越界");
      const Impl::Page& p = m.pages[pi];
      if (p.id == kNoPage) return Status::Invalid("validate: 桶索引指向墓碑页");
      if (kind_index(p.kind) != k) return Status::Invalid("validate: 桶索引与页的 kind 不一致");
    }
  }

  // ---- 4. 统计与实测一致 ----
  u64 in_use = 0;
  u64 reserved = 0;
  u64 bucket_in_use[kKindCount] = {};
  for (const Impl::Page& p : m.pages) {
    if (p.id == kNoPage) continue;
    in_use += p.bytes_in_use;
    reserved += p.bytes_reserved;
    bucket_in_use[kind_index(p.kind)] += p.bytes_in_use;
  }
  if (in_use != m.stats.bytes_in_use) {
    return Status::Invalid("validate: stats.bytes_in_use " + std::to_string(m.stats.bytes_in_use) +
                           " != 实测 " + std::to_string(in_use));
  }
  if (reserved != m.stats.bytes_reserved) {
    return Status::Invalid("validate: stats.bytes_reserved " + std::to_string(m.stats.bytes_reserved) +
                           " != 实测 " + std::to_string(reserved));
  }
  for (u32 k = 0; k < kKindCount; ++k) {
    if (bucket_in_use[k] != m.stats.bucket_bytes_in_use[k]) {
      return Status::Invalid("validate: 桶 " + std::to_string(k) + " 的字节计数与实测不一致");
    }
  }
  if (m.live_page_count() != m.stats.page_count) {
    return Status::Invalid("validate: stats.page_count 与实测页数不一致");
  }
  // 页的物理占用不能超过预算(若提供预算)。
  if (m.cfg.memory_budget != 0 && m.resident_page_bytes() > m.cfg.memory_budget) {
    return Status::Invalid("validate: 驻留页字节 " + std::to_string(m.resident_page_bytes()) +
                           " 超过预算 " + std::to_string(m.cfg.memory_budget));
  }
  return Status::Ok_();
}

// ============================================================================
// 单测/后端查询
// ============================================================================

bool VulkanPagingAllocator::has_vma() const { return impl_->vma_ready; }

bool VulkanPagingAllocator::vma_frame_index_enabled() const { return impl_->vma_frame_requested; }

u32 VulkanPagingAllocator::bucket_free_block_count(MemoryKind kind) const {
  if (!kind_in_range(kind)) return 0;
  const Impl& m = *impl_;
  u32 n = 0;
  for (u32 pi : m.buckets[kind_index(kind)].page_idx) {
    if (pi == kNoPage) continue;
    n += Impl::free_block_count(m.pages[pi]);
  }
  return n;
}

u64 VulkanPagingAllocator::largest_free_block(MemoryKind kind) const {
  if (!kind_in_range(kind)) return 0;
  const Impl& m = *impl_;
  u64 best = 0;
  for (u32 pi : m.buckets[kind_index(kind)].page_idx) {
    if (pi == kNoPage) continue;
    best = (std::max)(best, Impl::largest_free(m.pages[pi]));
  }
  return best;
}

u32 VulkanPagingAllocator::free_extents(MemoryKind kind, std::vector<FreeBlockInfo>* out) const {
  if (!kind_in_range(kind)) return 0;
  const Impl& m = *impl_;
  if (out) out->clear();
  u32 n = 0;
  for (u32 pi : m.buckets[kind_index(kind)].page_idx) {
    if (pi == kNoPage) continue;
    const Impl::Page& p = m.pages[pi];
    for (u32 i = 0; i < p.slots.size(); ++i) {
      if (!p.slots[i].in_free_list) continue;
      ++n;
      if (out) {
        FreeBlockInfo info;
        info.offset = p.slots[i].offset;
        info.size = p.geom_capacity(i);
        out->push_back(info);
      }
    }
  }
  if (out) std::sort(out->begin(), out->end(), [](const FreeBlockInfo& a, const FreeBlockInfo& b) {
    return a.offset < b.offset;
  });
  return n;
}

u32 VulkanPagingAllocator::listed_slots(MemoryKind kind, std::vector<SubAllocInfo>* out) const {
  if (!kind_in_range(kind)) return 0;
  const Impl& m = *impl_;
  if (out) out->clear();
  u32 n = 0;
  for (u32 pi : m.buckets[kind_index(kind)].page_idx) {
    if (pi == kNoPage) continue;
    const Impl::Page& p = m.pages[pi];
    for (u32 i = 0; i < p.slots.size(); ++i) {
      const Impl::Slot& s = p.slots[i];
      ++n;
      if (out) {
        SubAllocInfo info;
        info.kind = p.kind;
        info.alive = !s.in_free_list;
        info.id.page_id = p.id;
        info.id.offset = static_cast<u32>(s.offset);
        info.id.size = s.in_free_list ? 0 : s.size;
        info.id.id = s.in_free_list ? 0 : s.id;
        out->push_back(info);
      }
    }
  }
  if (out) {
    std::sort(out->begin(), out->end(), [](const SubAllocInfo& a, const SubAllocInfo& b) {
      if (a.id.page_id != b.id.page_id) return a.id.page_id < b.id.page_id;
      return a.id.offset < b.id.offset;
    });
  }
  return n;
}

u32 VulkanPagingAllocator::page_total() const {
  return static_cast<u32>(impl_->live_page_count());
}

u64 VulkanPagingAllocator::total_page_bytes() const {
  const Impl& m = *impl_;
  u64 sum = 0;
  for (const Impl::Page& p : m.pages) {
    if (p.id == kNoPage) continue;
    sum += p.page_size;
  }
  return sum;
}

// ============================================================================
// 【t52 t19】VMA 真实账本 —— vmaCalculateStatistics + vmaBuildStatsString
// ============================================================================
//
// 为什么这个函数是**必须**的：t14/t15/t18 反复拿 "GL mtrack 4.5 GB" 去比
// total_page_bytes() 的 439 MB，然后推断"剩下的在驱动侧、应用侧无法溯源"。
// 但 total_page_bytes() 只是把 Impl::pages 的 page_size 加起来 —— 那是**我们的记账**，
// 不是 VMA 的账本。VMA 手里有两个我们从来没问过的数：
//   · total.blockBytes       —— VMA 实际持有多少 VkDeviceMemory（VMA 以块为单位向驱动要）
//   · total.allocationBytes  —— 其中多少被某次 allocation 占住（块内的碎片/空洞不算）
// blockBytes 才是能和 GL mtrack 直接对表的那个数：VMA 的块可能就是驱动侧那几 GB 的来源。
//
// 只读：不碰 pages / buckets / stats，不改变任何分配状态。
//
// 采样点（沿调用链）：
//   · SceneRenderer::create_resources 末 —— "只有资源、还没交换链"
//   · VulkanSwapchain::log_chain_footprint 末 —— "资源 + 本帧交换链"
//   · ~VulkanPagingAllocator 的 free 前/后 —— 归还前应与最后一次一致；归还后必须归零
//
// 返回值 = VMA total.blockBytes（VkDeviceSize 字节），纯软件态返回 0。
u64 VulkanPagingAllocator::log_vma_stats(const char* tag, bool dump_json) const {
  const Impl& m = *impl_;
  if (!m.vma_ready || m.vma == VK_NULL_HANDLE) {
    // 纯软件态（单测）：没有 VMA 就没有账本，如实报 0 而不是假装有数。
    return 0;
  }
  const char* t = (tag == nullptr) ? "-" : tag;

  VmaTotalStatistics ts{};
  vmaCalculateStatistics(m.vma, &ts);
  // VMA 3.5.0 的层级是 VmaTotalStatistics → VmaDetailedStatistics → VmaStatistics：
  // blockCount/allocationCount/blockBytes/allocationBytes 在 .statistics 里，
  // unusedRangeCount 在外层。别写成 tot.blockBytes（那是 2.x 的老布局）。
  const VmaDetailedStatistics& tot = ts.total;
  const VmaStatistics& tst = tot.statistics;

  const u64 kb = 1024ull;
  const u64 block_kb = static_cast<u64>(tst.blockBytes) / kb;
  const u64 alloc_kb = static_cast<u64>(tst.allocationBytes) / kb;

  // ---- 汇总行：total 一行，够回答"4 GB 归谁" ----
  // 注意 unit=KB；unusedRanges 是块内空着的区间数（不是字节），故意保留原单位。
#if defined(__ANDROID__)
  __android_log_print(
      ANDROID_LOG_INFO, "MagicBlocks",
      "[VMA] %s total allocs=%llu blocks=%llu blockBytes=%lluKB allocationBytes=%lluKB "
      "unusedBytes=%lluKB unusedRanges=%llu 我们的页字节=%lluKB 块/页倍数=%llu/100",
      t, static_cast<unsigned long long>(tst.allocationCount),
      static_cast<unsigned long long>(tst.blockCount),
      static_cast<unsigned long long>(block_kb),
      static_cast<unsigned long long>(alloc_kb),
      static_cast<unsigned long long>(static_cast<u64>(tst.blockBytes - tst.allocationBytes) / kb),
      static_cast<unsigned long long>(tot.unusedRangeCount),
      static_cast<unsigned long long>(total_page_bytes() / kb),
      static_cast<unsigned long long>(total_page_bytes() ? block_kb * 100ull / (total_page_bytes() / kb) : 0ull));
#else
  std::fprintf(stderr,
               "[VMA] %s total allocs=%llu blocks=%llu blockBytes=%lluKB allocationBytes=%lluKB "
               "unusedBytes=%lluKB unusedRanges=%llu 我们的页字节=%lluKB 块/页倍数=%llu/100\n",
               t, static_cast<unsigned long long>(tst.allocationCount),
               static_cast<unsigned long long>(tst.blockCount),
               static_cast<unsigned long long>(block_kb),
               static_cast<unsigned long long>(alloc_kb),
               static_cast<unsigned long long>(static_cast<u64>(tst.blockBytes - tst.allocationBytes) / kb),
               static_cast<unsigned long long>(tot.unusedRangeCount),
               static_cast<unsigned long long>(total_page_bytes() / kb),
               static_cast<unsigned long long>(total_page_bytes() ? block_kb * 100ull / (total_page_bytes() / kb) : 0ull));
#endif

  // 逐桶页数/占用：汇总行只说"一共多少"，这里回答"哪个桶占的"。
  // 真机上查显存归属全靠它（t52 实测靠它定位到 Uniform 桶 61 张 64 MiB 页 = 4.0 GB）。
  for (u32 k = 0; k < kKindCount; ++k) {
    const u64 kind_pages = static_cast<u64>(m.buckets[k].page_idx.size());
    if (kind_pages == 0) continue;
    const u64 psz = resources::page_kind_of(static_cast<MemoryKind>(k)) ==
                            resources::PageKind::Device
                        ? m.cfg.device_page_size
                        : m.cfg.host_page_size;
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                        "[PAGES] %s kind=%s pages=%llu pageSize=%lluKB inUse=%lluKB",
                        t, kind_name(static_cast<MemoryKind>(k)),
                        static_cast<unsigned long long>(kind_pages),
                        static_cast<unsigned long long>(psz / 1024ull),
                        static_cast<unsigned long long>(
                            m.stats.bucket_bytes_in_use[k] / 1024ull));
#else
    std::fprintf(stderr, "[PAGES] %s kind=%s pages=%llu pageSize=%lluKB inUse=%lluKB\n", t,
                 kind_name(static_cast<MemoryKind>(k)),
                 static_cast<unsigned long long>(kind_pages),
                 static_cast<unsigned long long>(psz / 1024ull),
                 static_cast<unsigned long long>(m.stats.bucket_bytes_in_use[k] / 1024ull));
#endif
  }

  // ---- 【t52 t20】逐条分配审计 ----
  // 汇总数字回答"一共多少"，这张表回答"每一条向驱动要了什么、实际落在哪、该不该
  // 要 CPU 访问"。
  //
  // 【为什么是"增量打印"而不是"只打一次"或"每次全打"】
  //   · 只打一次 → 第一次埋点在 create_resources（swapchain 还没建），
  //     交换链那 8 张图的审计行永远看不到 —— 实测踩过，日志里只有 5 条。
  //   · 每次全打 → 每次 20 行 × 多次采样，刷屏且淹没关键行。
  //   → 只打"上次之后新增的那些"（audit_printed 记水位），信息不丢、不重复。
  if (m.audit_printed < m.audit.size()) {
    u64 total_req = 0;
    u64 total_dev_local = 0;
    u64 total_cpu_access = 0;
    u64 waste_cpu_access = 0;  // 不需要 CPU 访问却拿到 HOST_VISIBLE 的字节数
    for (std::size_t i = m.audit_printed; i < m.audit.size(); ++i) {
      const AllocationAudit& a = m.audit[i];
      total_req += a.size;
      if (a.device_local_requested) total_dev_local += a.size;
      if (a.needs_cpu_access) total_cpu_access += a.size;
      // 「白要了 CPU 可见性」：用途不需要 CPU 访问，实际却在 HOST_VISIBLE 类型上。
      if (!a.needs_cpu_access && (a.actual_flags & 0x2u) != 0) waste_cpu_access += a.size;
#if defined(__ANDROID__)
      __android_log_print(
          ANDROID_LOG_INFO, "MagicBlocks",
          "[ALLOC] t=%s name=%s size=%lluKB type=%u heap=%u "
          "req(usage=%s required=0x%x preferred=0x%x flags=0x%x) "
          "actual=0x%x[%s] purpose=%s devlocal=%d needcpu=%d pool=%d",
          t, a.name.c_str(), static_cast<unsigned long long>(a.size / kb), a.memory_type_index,
          a.heap_index, usage_name(a.usage), a.required_flags, a.preferred_flags, a.alloc_flags,
          a.actual_flags, flags_string(a.actual_flags).c_str(), a.purpose,
          a.device_local_requested ? 1 : 0, a.needs_cpu_access ? 1 : 0, a.used_pool ? 1 : 0);
#else
      std::fprintf(stderr,
                   "[ALLOC] t=%s name=%s size=%lluKB type=%u heap=%u "
                   "req(usage=%s required=0x%x preferred=0x%x flags=0x%x) "
                   "actual=0x%x[%s] purpose=%s devlocal=%d needcpu=%d pool=%d\n",
                   t, a.name.c_str(), static_cast<unsigned long long>(a.size / kb),
                   a.memory_type_index, a.heap_index, usage_name(a.usage), a.required_flags,
                   a.preferred_flags, a.alloc_flags, a.actual_flags,
                   flags_string(a.actual_flags).c_str(), a.purpose,
                   a.device_local_requested ? 1 : 0, a.needs_cpu_access ? 1 : 0,
                   a.used_pool ? 1 : 0);
#endif
    }
#if defined(__ANDROID__)
    __android_log_print(
        ANDROID_LOG_INFO, "MagicBlocks",
        "[ALLOC] %s SUMMARY count=%llu totalReq=%lluKB devlocalReq=%lluKB needCpu=%lluKB "
        "白要HOST_VISIBLE=%lluKB",
        t, static_cast<unsigned long long>(m.audit.size() - m.audit_printed),
        static_cast<unsigned long long>(total_req / kb),
        static_cast<unsigned long long>(total_dev_local / kb),
        static_cast<unsigned long long>(total_cpu_access / kb),
        static_cast<unsigned long long>(waste_cpu_access / kb));
#else
    std::fprintf(stderr,
                 "[ALLOC] %s SUMMARY count=%llu totalReq=%lluKB devlocalReq=%lluKB needCpu=%lluKB "
                 "白要HOST_VISIBLE=%lluKB\n",
                 t, static_cast<unsigned long long>(m.audit.size() - m.audit_printed),
                 static_cast<unsigned long long>(total_req / kb),
                 static_cast<unsigned long long>(total_dev_local / kb),
                 static_cast<unsigned long long>(total_cpu_access / kb),
                 static_cast<unsigned long long>(waste_cpu_access / kb));
#endif
    // 水位推进到最后：下一次采样只打这之后新增的分配。
    m.audit_printed = m.audit.size();
  }

  // ---- 逐 memoryType / 逐 heap ----
  // memoryTypeCount-memoryHeapCount 由 VMA 在 CreateInfo 里给出（我们没填就由它自己探测）。
  const u32 mtc = m.vma_memory_type_count;
  const u32 mhc = m.vma_memory_heap_count;
  for (u32 i = 0; i < mtc; ++i) {
    const VmaDetailedStatistics& s = ts.memoryType[i];
    const VmaStatistics& ss = s.statistics;
    if (ss.allocationCount == 0 && ss.blockCount == 0) continue;  // 空类型不占日志
#if defined(__ANDROID__)
    __android_log_print(
        ANDROID_LOG_INFO, "MagicBlocks",
        "[VMA] %s memoryType[%u] allocs=%llu blocks=%llu blockBytes=%lluKB allocationBytes=%lluKB "
        "unusedBytes=%lluKB",
        t, i, static_cast<unsigned long long>(ss.allocationCount),
        static_cast<unsigned long long>(ss.blockCount),
        static_cast<unsigned long long>(static_cast<u64>(ss.blockBytes) / kb),
        static_cast<unsigned long long>(static_cast<u64>(ss.allocationBytes) / kb),
        static_cast<unsigned long long>((static_cast<u64>(ss.blockBytes) - static_cast<u64>(ss.allocationBytes)) / kb));
#else
    std::fprintf(stderr,
                 "[VMA] %s memoryType[%u] allocs=%llu blocks=%llu blockBytes=%lluKB "
                 "allocationBytes=%lluKB unusedBytes=%lluKB\n",
                 t, i, static_cast<unsigned long long>(ss.allocationCount),
                 static_cast<unsigned long long>(ss.blockCount),
                 static_cast<unsigned long long>(static_cast<u64>(ss.blockBytes) / kb),
                 static_cast<unsigned long long>(static_cast<u64>(ss.allocationBytes) / kb),
                 static_cast<unsigned long long>((static_cast<u64>(ss.blockBytes) - static_cast<u64>(ss.allocationBytes)) / kb));
#endif
  }
  for (u32 i = 0; i < mhc; ++i) {
    const VmaDetailedStatistics& s = ts.memoryHeap[i];
    const VmaStatistics& ss = s.statistics;
    if (ss.allocationCount == 0 && ss.blockCount == 0) continue;
#if defined(__ANDROID__)
    __android_log_print(
        ANDROID_LOG_INFO, "MagicBlocks",
        "[VMA] %s memoryHeap[%u] allocs=%llu blocks=%llu blockBytes=%lluKB allocationBytes=%lluKB",
        t, i, static_cast<unsigned long long>(ss.allocationCount),
        static_cast<unsigned long long>(ss.blockCount),
        static_cast<unsigned long long>(static_cast<u64>(ss.blockBytes) / kb),
        static_cast<unsigned long long>(static_cast<u64>(ss.allocationBytes) / kb));
#else
    std::fprintf(stderr,
                 "[VMA] %s memoryHeap[%u] allocs=%llu blocks=%llu blockBytes=%lluKB "
                 "allocationBytes=%lluKB\n",
                 t, i, static_cast<unsigned long long>(ss.allocationCount),
                 static_cast<unsigned long long>(ss.blockCount),
                 static_cast<unsigned long long>(static_cast<u64>(ss.blockBytes) / kb),
                 static_cast<unsigned long long>(static_cast<u64>(ss.allocationBytes) / kb));
#endif
  }

  // ---- 逐块 JSON：detailedMap=VK_TRUE 才有每个 block 的 offset/size ----
  // 每个 allocation 都带 pName（由 allocation_name() 命名），所以这份 JSON
  // 能直接把 "哪块 VkDeviceMemory 的哪个 offset、多大、叫什么" 一条条列出来。
  if (dump_json) {
    char* json = nullptr;
    vmaBuildStatsString(m.vma, &json, VK_TRUE);
    if (json != nullptr) {
      std::string path;
#if defined(__ANDROID__)
      // 落地位置是**试出来的**，四次真机实测都失败，别再试第五个路径：
      //   1) /data/local/tmp/                  drwxrwx--x shell:shell，app 非 shell 组 → EACCES
      //   2) files/（/data/user/0/<pkg>/files） app 自己可写，但 adb 侧读不到（见下）
      //   3) /sdcard/Android/data/<pkg>/files  app 没申请任何存储权限 → 把目录建成 shell:ext_data_rw
      //      之后 app 写仍然 EACCES
      // 结论：**路径方案本身不通**，必须由 Java 侧（有 Context / Environment API）给目录。
      // 这里退化成相对路径 = 进程 cwd = /data/user/0/<pkg>，由 Kotlin 在 debug 包上 chdir 进来，
      // 再用 root 拥有的 debug 通道 / `run-as` + `adb shell su` 之外的办法取。
      // 实际采用：走 logcat 的完整 JSON 分片（见下面的 dump_json 分支），文件只是尽力而为。
      path = "files/mb-vma-stats.txt";
#else
      path = "mb-vma-stats.txt";
#endif
      std::FILE* f = std::fopen(path.c_str(), "wb");
      if (f != nullptr) {
        const std::size_t n = std::strlen(json);
        const std::size_t wrote = std::fwrite(json, 1, n, f);
        std::fclose(f);
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                            "[VMA] %s statsString -> %s (%llu bytes, wrote=%llu)", t, path.c_str(),
                            static_cast<unsigned long long>(n),
                            static_cast<unsigned long long>(wrote));
#endif
      } else {
#if defined(__ANDROID__)
        // 打不开不算完：Android 上文件通道本来就是"尽力而为"，真正的取数通道是下面的 logcat 分片。
        __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                            "[VMA] %s 打不开 %s，改走 logcat 分片", t, path.c_str());
#else
        std::fprintf(stderr, "[VMA] %s 打不开 %s，JSON 丢弃\n", t, path.c_str());
#endif
      }

#if defined(__ANDROID__)
      // ---- 取数主通道：把统计 JSON 切片塞进 logcat ----
      //
      // 为什么不用文件：这份 JSON 唯一"应用可写 + 宿主可读"的位置在真机上并不存在。
      // 实测三条路全是 EACCES（app data 被 SELinux 判为 runas 不可读；外部私有目录
      // 因为本包没申请任何存储权限而只有 shell 自己可写）。logcat 是应用**一定能写**、
      // 宿主**一定能读**的通道，所以把 JSON 切段打出去，抓下来按序拼回即可。
      //
      // 格式：`[VMAJSON] <tag> <seq>/<total> <chunk>`，seq 从 0 起，chunk 是一段原样字符串
      // （含换行；logcat 会把一段里的换行当多条打印，所以先去掉换行、只留 JSON 的语义字符）。
      {
        const char* s = json;
        const std::size_t total_len = std::strlen(s);
        // 800 而不是 1800：真机 logcat 对**单条消息**有硬上限（实测 1024 字节，超出直接截断，
        // 且不报错）。头一次用 1800 就在段间丢了字符，拼回来的 JSON 是坏的。
        // 800 + 前缀 ≈ 850，离上限留足余量。
        constexpr std::size_t kChunk = 800;
        const std::size_t nchunks = (total_len + kChunk - 1) / kChunk;
        __android_log_print(ANDROID_LOG_INFO, "MagicBlocks", "[VMAJSON] BEGIN %s len=%llu chunks=%llu",
                            t, static_cast<unsigned long long>(total_len),
                            static_cast<unsigned long long>(nchunks));
        for (std::size_t idx = 0; idx < nchunks; ++idx) {
          const std::size_t off = idx * kChunk;
          const std::size_t len = (total_len - off < kChunk) ? (total_len - off) : kChunk;
          std::string piece(s + off, len);
          // logcat 按行切分，段内换行一律换成空格：JSON 里换行只是排版，去掉不影响语义。
          for (char& c : piece) {
            if (c == '\n' || c == '\r') c = ' ';
          }
          // 段尾补一个 4 位长度校验，拼装侧据此发现"被 logcat 截断"的段。
          __android_log_print(ANDROID_LOG_INFO, "MagicBlocks", "[VMAJSON] %s %llu/%llu %04llu %s", t,
                              static_cast<unsigned long long>(idx),
                              static_cast<unsigned long long>(nchunks),
                              static_cast<unsigned long long>(len), piece.c_str());
        }
        __android_log_print(ANDROID_LOG_INFO, "MagicBlocks", "[VMAJSON] END %s", t);
      }
#endif

      vmaFreeStatsString(m.vma, json);
    }
  }

  return static_cast<u64>(tst.blockBytes);
}

bool VulkanPagingAllocator::page_desc_at(u32 index, resources::PageDesc* out) const {
  if (out == nullptr) return false;
  const Impl& m = *impl_;
  if (index >= m.pages.size()) return false;
  return page_desc(m.pages[index].id, out);
}

bool VulkanPagingAllocator::page_kind(u32 page_id, MemoryKind* kind) const {
  if (kind == nullptr) return false;
  const Impl& m = *impl_;
  const Impl::Page* p = m.page_of(page_id);
  if (p == nullptr) return false;
  *kind = p->kind;
  return true;
}

u32 VulkanPagingAllocator::page_slot_capacity(u32 page_id) const {
  const Impl& m = *impl_;
  const Impl::Page* p = m.page_of(page_id);
  return p == nullptr ? 0 : static_cast<u32>(p->slot_count);
}

u32 VulkanPagingAllocator::page_slots_used(u32 page_id) const {
  const Impl& m = *impl_;
  const Impl::Page* p = m.page_of(page_id);
  if (p == nullptr) return 0;
  u32 used = 0;
  for (const Impl::Slot& s : p->slots) {
    if (!s.in_free_list) ++used;
  }
  return used;
}

void VulkanPagingAllocator::set_vma_frame_index_enabled(bool enabled) {
  impl_->frame_index_push_enabled = enabled;
}

u64 VulkanPagingAllocator::next_logical_id() const { return impl_->logical_id_hi; }

// ---------------------------------------------------------------- 图像绑定(G4)
//
// L0 的 vulkan_target.cpp 原来为颜色/深度附件与读回缓冲直接调 vkAllocateMemory。
// L1 之后全仓零裸分配(G4),这些位置必须由分配器出内存。与桶内子分配的区别:
//   - VkImage 必须整块绑定到一个 VmaAllocation 的 offset 0,**不能**与别的资源共享,
//     所以图像走"专用整页"(仍是一次 vmaAllocateMemory,计入 vma_alloc_count);
//   - 这类页不进桶、不进 LRU、不切 64 KiB 槽位,由创建者在销毁时显式 release。

device::Result<VulkanPagingAllocator::ImagePageResult>
VulkanPagingAllocator::allocate_image_page(const ImagePageRequest& req) {
  Impl& m = *impl_;
  if (req.size == 0) return Status::Invalid("allocate_image_page: size 必须 > 0");

  Impl::Page p;
  p.id = m.next_page_id++;
  // 图像页借 Texture 桶占位(仅用于页内记账,不参与该桶的空闲链复用)。
  p.kind = MemoryKind::Texture;
  p.page_kind = req.device_local ? resources::PageKind::Device : resources::PageKind::HostVisible;
  p.page_size = req.size;
  p.slot_count = 0;  // 不切槽位
  p.image_bound = true;
  p.slots.clear();

  if (!m.vma_ready || m.vma == VK_NULL_HANDLE) {
    // 纯软件态(单测):用 vector 模拟整页,让图像绑定路径在没有 GPU 时也能被验证。
    p.host_storage.assign(static_cast<std::size_t>(req.size), 0);
    if (!req.device_local) p.host_ptr = p.host_storage.data();
    ++m.stats.vma_alloc_count;
  } else {
    VkMemoryRequirements mem_req{};
    mem_req.size = static_cast<VkDeviceSize>(req.size);
    mem_req.alignment = req.alignment == 0 ? 1 : static_cast<VkDeviceSize>(req.alignment);
    mem_req.memoryTypeBits = req.memory_type_bits;

    VmaAllocationCreateInfo aci{};
    // 【t52 t20-②】memoryless 通路。要不到 LAZILY_ALLOCATED 就**回落**到普通
    // DEVICE_LOCAL，并留日志 —— 不允许"以为省了 291 MB，其实没省"。
    // 这里不重复检查格式是否支持（那是调用方 create_image 的职责，它才拿得到
    // VkFormatProperties）；这里只关心"这个 memoryType 我们能不能真拿到"。
    bool memoryless_active = false;
    if (req.memoryless && m.vma_ready && m.vma != VK_NULL_HANDLE) {
      // 先确认设备真的有 LAZILY_ALLOCATED 的 type，否则连试都不必试。
      bool have_lazy = false;
      for (u32 i = 0; i < m.vma_memory_type_count && i < VK_MAX_MEMORY_TYPES; ++i) {
        if ((m.vma_type_flags[i] & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) != 0) {
          have_lazy = true;
          break;
        }
      }
      if (have_lazy) {
        aci.usage = VMA_MEMORY_USAGE_UNKNOWN;
        aci.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                            VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
        aci.flags = 0;
        mem_req.memoryTypeBits = req.memory_type_bits;
        memoryless_active = true;
      } else {
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                            "[MEMLESS] %s 请求 memoryless 但本机没有 LAZILY_ALLOCATED 类型，"
                            "回落普通 DEVICE_LOCAL",
                            (req.name != nullptr ? req.name : "(unnamed)"));
#else
        std::fprintf(stderr,
                     "[MEMLESS] %s 请求 memoryless 但本机没有 LAZILY_ALLOCATED 类型，"
                     "回落普通 DEVICE_LOCAL\n",
                     (req.name != nullptr ? req.name : "(unnamed)"));
#endif
      }
    }
    if (!memoryless_active) {
      if (req.device_local) {
        // 同 create_page:AUTO_* usage 需要分配器带扩展标志,否则 FEATURE_NOT_PRESENT。
        aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        aci.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        // 【t52 t20】③ 可切换的内存类型策略（0=现状，1=Type1，2=Type0）。
        // 只影响"挑哪一类"，不改容量；有没有收益必须实测，见报告。
        (void)m.apply_gpu_only_type(m.cfg.gpu_only_memory_type_index, aci, &aci);
        // 【t52 t20】① 图像页走专用 pool（块大小 ≈ 需求本身，不再预留 256 MB）。
        if (m.cfg.image_dedicated_pool && m.ensure_image_pool()) {
          aci.pool = m.image_pool;
        }
      } else {
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.requiredFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                    VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
      }
    }
    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo info{};
    VkResult r = vmaAllocateMemory(m.vma, &mem_req, &aci, &allocation, &info);
    ++m.stats.vma_alloc_count;  // M5:真实 vma* 调用才 +1
    if (r != VK_SUCCESS && memoryless_active) {
      // memoryless 失败不能连带把图像建不出来 —— 退回普通 DEVICE_LOCAL 重试一次，
      // 并把失败原因和"已回落"一起记下来（否则这条图像会凭空消失）。
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                          "[MEMLESS] %s LAZILY_ALLOCATED 分配失败(VkResult=%d)，回落普通 "
                          "DEVICE_LOCAL 重试",
                          (req.name != nullptr ? req.name : "(unnamed)"), static_cast<int>(r));
#else
      std::fprintf(stderr,
                   "[MEMLESS] %s LAZILY_ALLOCATED 分配失败(VkResult=%d)，回落普通 "
                   "DEVICE_LOCAL 重试\n",
                   (req.name != nullptr ? req.name : "(unnamed)"), static_cast<int>(r));
#endif
      memoryless_active = false;
      aci = VmaAllocationCreateInfo{};
      aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
      aci.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      (void)m.apply_gpu_only_type(m.cfg.gpu_only_memory_type_index, aci, &aci);
      if (m.cfg.image_dedicated_pool && m.ensure_image_pool()) {
        aci.pool = m.image_pool;
      }
      r = vmaAllocateMemory(m.vma, &mem_req, &aci, &allocation, &info);
      ++m.stats.vma_alloc_count;
    }
    if (r != VK_SUCCESS) return Status::OOM(fmt_err("vmaAllocateMemory(图像页)", r));
    if (req.memoryless) {
      // 无论走哪条路，都要在日志里留下"这块最后到底是不是 memoryless"。
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                          "[MEMLESS] %s 结果=%s type=%u size=%lluKB", 
                          (req.name != nullptr ? req.name : "(unnamed)"),
                          memoryless_active ? "MEMORYLESS" : "FALLBACK",
                          static_cast<unsigned>(info.memoryType),
                          static_cast<unsigned long long>(req.size / 1024));
#else
      std::fprintf(stderr, "[MEMLESS] %s 结果=%s type=%u size=%lluKB\n",
                   (req.name != nullptr ? req.name : "(unnamed)"),
                   memoryless_active ? "MEMORYLESS" : "FALLBACK",
                   static_cast<unsigned>(info.memoryType),
                   static_cast<unsigned long long>(req.size / 1024));
#endif
    }
    p.vma_allocation = allocation;
    // 【t52 t19】命名：调用方没给名字时退化成 "image#<pageid>"。
    name_allocation(m.vma, allocation,
                    (req.name != nullptr && req.name[0] != '\0'
                         ? (std::string(req.name) + "#" + std::to_string(p.id))
                         : (std::string("image#") + std::to_string(p.id)))
                        .c_str());
    // 【t52 t20】请求审计：名字用调用方给的那个（"swapchain.ms"），而不是
    // record_audit 内部拼的 purpose#id —— 审计表要和 VMA JSON 里的 pName 对得上。
    m.record_audit(p.id, req.size, aci, info, req.purpose, req.device_local,
                   req.needs_cpu_access, req.name);
  // 映射:分配时已带 VMA_ALLOCATION_CREATE_MAPPED_BIT,VMA 会把地址写进
  // info.pMappedData。**优先用它**,不要无脑再 vmaMapMemory 一次 —— 那会让
  // MapCount 变成 2,释放时必须还两次,是个纯粹自找的对称负担。
  // 只在 pMappedData 为空时(某些主机可见堆不保证常驻)才自己 map。
  if (!p.host_ptr && !req.device_local && m.vma_ready && m.vma != VK_NULL_HANDLE) {
    if (info.pMappedData != nullptr) {
      p.host_ptr = static_cast<std::uint8_t*>(info.pMappedData);
      p.host_mapped = true;
      // 持久映射,不占 m_MapCount。
    } else {
      void* vma_mapped = nullptr;
      if (vmaMapMemory(m.vma, p.vma_allocation, &vma_mapped) == VK_SUCCESS) {
        p.host_ptr = static_cast<std::uint8_t*>(vma_mapped);
        p.host_mapped = vma_mapped != nullptr;
        if (vma_mapped != nullptr) p.vma_map_count = 1;
      }
    }
  }
  }

  m.pages.push_back(std::move(p));
  const u32 index = static_cast<u32>(m.pages.size() - 1);
  // 保持 "page_id == pages 下标" 的不变量(与 create_page 一致),句柄可预测。
  m.pages[index].id = index;
  ++m.live_count;
  m.resident_bytes += m.pages[index].page_size;
  m.live_index.push_back(index);
  m.stats.page_count = m.live_page_count();
  // 图像页不计入桶占用(bytes_in_use/bytes_reserved 只统计桶内子块)。
  ++m.stats.allocation_count;
  return ImagePageResult{m.pages[index].id};
}

device::Status VulkanPagingAllocator::bind_image_page(u32 page_id, std::uintptr_t image) {
  Impl& m = *impl_;
  Impl::Page* p = m.page_of(page_id);
  if (p == nullptr) return Status::Invalid("bind_image_page: 页不存在");
  if (!p->image_bound) return Status::Invalid("bind_image_page: 该页不是图像页");
  if (image == 0) return Status::Invalid("bind_image_page: image 句柄为空");
  if (!m.vma_ready || m.vma == VK_NULL_HANDLE) return Status::Ok_();  // 纯软件态无绑定

  const VkImage vk_image = reinterpret_cast<VkImage>(image);
  const VkResult r = vmaBindImageMemory(m.vma, p->vma_allocation, vk_image);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vmaBindImageMemory", r));
  return Status::Ok_();
}

device::Status VulkanPagingAllocator::bind_buffer_page(u32 page_id, std::uintptr_t buffer) {
  Impl& m = *impl_;
  Impl::Page* p = m.page_of(page_id);
  if (p == nullptr) return Status::Invalid("bind_buffer_page: 页不存在");
  if (!p->image_bound) return Status::Invalid("bind_buffer_page: 该页不是专用页");
  if (buffer == 0) return Status::Invalid("bind_buffer_page: buffer 句柄为空");
  if (!m.vma_ready || m.vma == VK_NULL_HANDLE) {
    p->buffer_bound = true;  // 纯软件态无真实绑定
    return Status::Ok_();
  }

  const VkBuffer vk_buffer = reinterpret_cast<VkBuffer>(buffer);
  const VkResult r = vmaBindBufferMemory(m.vma, p->vma_allocation, vk_buffer);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vmaBindBufferMemory", r));
  p->buffer_bound = true;
  return Status::Ok_();
}

device::Status VulkanPagingAllocator::release_image_page(u32 page_id) {
  Impl& m = *impl_;
  const Impl::Page* found = m.page_of(page_id);
  if (found == nullptr) return Status::Invalid("release_image_page: 页不存在");
  if (!found->image_bound) return Status::Invalid("release_image_page: 该页不是图像页");

  // page_of 本身就是按 "page_id == 下标" 取页，下标就是 page_id —— 不必线性查找。
  Impl::Page& p = m.pages[page_id];
  if (m.vma_ready && m.vma != VK_NULL_HANDLE && p.vma_allocation != VK_NULL_HANDLE) {
    // 同 free_page_storage:按 vma_map_count 精确还清映射再 free。
    // 少还一次 → ~VmaAllocation_T 断言;多还一次 → BlockAllocUnmap 断言。
    while (p.vma_map_count > 0) {
      vmaUnmapMemory(m.vma, p.vma_allocation);
      --p.vma_map_count;
    }
    vmaFreeMemory(m.vma, p.vma_allocation);
    ++m.stats.vma_free_count;
  } else if (!m.vma_ready) {
    ++m.stats.vma_free_count;
  }
  p.vma_allocation = VK_NULL_HANDLE;
  p.host_storage.clear();
  p.host_storage.shrink_to_fit();
  p.host_ptr = nullptr;
  p.host_mapped = false;
  p.vma_map_count = 0;
  p.id = kNoPage;
  p.image_bound = false;
  p.buffer_bound = false;
  // 图像页不参与桶、也不切槽位，bytes_in_use/bytes_reserved 恒为 0，
  // 只需把活页计数与下标表同步掉。
  --m.live_count;
  m.resident_bytes -= p.page_size;
  for (std::size_t k = 0; k < m.live_index.size(); ++k) {
    if (m.live_index[k] == page_id) {
      m.live_index[k] = m.live_index.back();
      m.live_index.pop_back();
      break;
    }
  }
  m.stats.page_count = m.live_count;
  ++m.stats.free_count;
  return Status::Ok_();
}

void* VulkanPagingAllocator::image_page_mapped_ptr(u32 page_id) const {
  const Impl& m = *impl_;
  const Impl::Page* p = m.page_of(page_id);
  if (p == nullptr || !p->image_bound) return nullptr;
  return p->host_ptr;
}

void* VulkanPagingAllocator::map_image_page(u32 page_id) {
  Impl& m = *impl_;
  Impl::Page* p = m.page_of(page_id);
  if (p == nullptr || !p->image_bound) return nullptr;
  if (p->host_ptr != nullptr) return p->host_ptr;  // 幂等
  if (p->page_kind != resources::PageKind::HostVisible) return nullptr;
  if (!m.vma_ready || m.vma == VK_NULL_HANDLE || p->vma_allocation == VK_NULL_HANDLE) {
    return nullptr;
  }
  void* mapped = nullptr;
  if (vmaMapMemory(m.vma, p->vma_allocation, &mapped) != VK_SUCCESS) return nullptr;
  p->host_ptr = static_cast<std::uint8_t*>(mapped);
  p->host_mapped = mapped != nullptr;
  return p->host_ptr;
}

void VulkanPagingAllocator::unmap_image_page(u32 page_id) {
  Impl& m = *impl_;
  Impl::Page* p = m.page_of(page_id);
  if (p == nullptr || !p->image_bound) return;
  if (p->host_ptr == nullptr) return;
  if (m.vma_ready && m.vma != VK_NULL_HANDLE && p->vma_allocation != VK_NULL_HANDLE) {
    // 同 unmap_page:持久映射不进 m_MapCount,计数为 0 时不要调 vmaUnmapMemory。
    if (p->vma_map_count > 0) {
      vmaUnmapMemory(m.vma, p->vma_allocation);
      --p->vma_map_count;
    }
  }
  p->host_ptr = nullptr;
  p->host_mapped = false;
}

u64 VulkanPagingAllocator::image_page_size(u32 page_id) const {
  const Impl& m = *impl_;
  const Impl::Page* p = m.page_of(page_id);
  return p == nullptr ? 0 : p->page_size;
}

// ============================================================================
// 桶页绑定指针(L1-C 的 VulkanBuffer / VulkanTexture 用)
// ============================================================================
//
// VMA 绑定态下页是一整块 VmaAllocation;这里把它的 VkDeviceMemory 与页首偏移
// 以 std::uintptr_t 报出去。**为什么不用 VmaAllocationInfo::offset**:那要求
// vmaGetAllocationInfo(不透明指针得再暴露一遍),而页内偏移实际上恒为 0
// ——页是 VMA 整页分配的、不与别的 VmaAllocation 共享 VkDeviceMemory。
// 纯软件态没有 VkDeviceMemory,直接返回 false(调用方据此走"无 Vk 对象"路径)。
bool VulkanPagingAllocator::page_memory_handle(u32 page_id, std::uintptr_t* out_memory,
                                               u64* out_offset) const {
  const Impl& m = *impl_;
  const Impl::Page* p = m.page_of(page_id);
  if (p == nullptr) return false;
  if (!m.vma_ready || m.vma == VK_NULL_HANDLE || p->vma_allocation == VK_NULL_HANDLE) {
    return false;
  }
  VmaAllocationInfo info{};
  vmaGetAllocationInfo(m.vma, p->vma_allocation, &info);
  if (info.deviceMemory == VK_NULL_HANDLE) return false;
  if (out_memory) {
    *out_memory = reinterpret_cast<std::uintptr_t>(info.deviceMemory);
  }
  if (out_offset) *out_offset = static_cast<u64>(info.offset);
  return true;
}

}  // namespace magicblocks::backend
