// MagicBlocks SDK —— L1 采样纹理槽声明的校验与查询(见 descriptor.h 的设计说明)
#include "magicblocks/resources/descriptor.h"
#include <string>

namespace magicblocks::resources {

bool validate_descriptor_slots(const std::vector<DescriptorSlot>& slots, std::string* why) {
  auto fail = [&](const std::string& m) {
    if (why != nullptr) *why = m;
    return false;
  };
  if (why != nullptr) why->clear();
  if (slots.empty()) return true;

  if (slots.size() > kMaxDescriptorSlotsPerSet) {
    return fail("descriptorSlots 有 " + std::to_string(slots.size()) + " 项,上限 " +
                std::to_string(kMaxDescriptorSlotsPerSet) +
                "(再大应当预烘焙成更少的图,而不是把 set 撑大)");
  }
  for (std::size_t i = 0; i < slots.size(); ++i) {
    const DescriptorSlot& s = slots[i];
    if (s.binding >= kMaxDescriptorSlotsPerSet) {
      return fail("descriptorSlots[" + std::to_string(i) + "].binding = " +
                  std::to_string(s.binding) + " 超出上限 " +
                  std::to_string(kMaxDescriptorSlotsPerSet));
    }
    if (s.kind != DescriptorKind::Texture2D && s.kind != DescriptorKind::Cube &&
        s.kind != DescriptorKind::StorageBuffer && s.kind != DescriptorKind::UniformBuffer) {
      return fail("descriptorSlots[" + std::to_string(i) + "].kind 不是合法枚举值(" +
                  std::to_string(static_cast<int>(s.kind)) + ")");
    }
    // count = shader 里声明的数组长度。0 是"占位符但什么都不绑",建出来
    // descriptorCount=0 —— Vulkan 允许但采样必得垃圾,没有正当用途。
    if (s.count == 0) {
      return fail("descriptorSlots[" + std::to_string(i) + "].count == 0:数组长度至少为 1");
    }
    // 数组占掉的是它覆盖的那几个 binding 号,所以上界要按 binding+count 判,
    // 不能只看 binding。越界会让后端建出一个 binding 号超上限的 layout。
    if (s.binding + s.count > kMaxDescriptorSlotsPerSet) {
      return fail("descriptorSlots[" + std::to_string(i) + "]: binding " +
                  std::to_string(s.binding) + " + count " + std::to_string(s.count) + " = " +
                  std::to_string(s.binding + s.count) + " 越过一个 set 的上限 " +
                  std::to_string(kMaxDescriptorSlotsPerSet));
    }
    if (s.stage_mask == 0) {
      return fail("descriptorSlots[" + std::to_string(i) +
                  "].stage_mask == 0:没有任何阶段能看到的绑定是死代码");
    }
    for (std::size_t j = 0; j < i; ++j) {
      // ★ 去重的粒度是 (set,binding)，不是 binding。
      // set0.b0 与 set1.b0 是两个不同资源，同号合法；同一 set 内重复才是打架。
      if (slots[j].set == s.set && slots[j].binding == s.binding) {
        return fail("descriptorSlots 里 set " + std::to_string(s.set) + " 的 binding " +
                    std::to_string(s.binding) +
                    " 重复声明(同一 set 内同一 binding 不能有两套布局)");
      }
      // ★ 数组会**占掉**它覆盖的 binding 号区间 [binding, binding+count)。
      // 写了 Cube[5] @ binding=1 之后,再声明 binding=3 就是两份布局抢同一个号 ——
      // Vulkan 侧表现为后写的那份把数组元素盖掉,采样读到别人的图。
      const DescriptorSlot& o = slots[j];
      const bool overlaps =
          s.set == o.set && s.binding < o.binding + o.count && o.binding < s.binding + s.count;
      if (overlaps) {
        return fail("descriptorSlots[" + std::to_string(i) + "] 的 binding " +
                    std::to_string(s.binding) + "(count " + std::to_string(s.count) +
                    ") 与 [" + std::to_string(j) + "] 的 binding " + std::to_string(o.binding) +
                    "(count " + std::to_string(o.count) + ") 覆盖了同一段 binding 号");
      }
    }
  }
  return true;
}

const DescriptorSlot* find_descriptor_slot_in_set(const std::vector<DescriptorSlot>& slots, u32 set,
                                                  u32 binding) {
  for (const DescriptorSlot& s : slots) {
    if (s.set == set && s.binding == binding) return &s;
  }
  return nullptr;
}

const DescriptorSlot* find_descriptor_slot(const std::vector<DescriptorSlot>& slots, u32 binding,
                                           std::string* why) {
  // 断言而不是转发 set=0：表里只要有任何一个非 0 set，单参数查询就不可能
  // 知道调用方想要哪个 set，返回什么都不对。
  for (const DescriptorSlot& s : slots) {
    if (s.set != 0) {
      if (why != nullptr) {
        *why = "该表含多 set（发现 set=" + std::to_string(s.set) +
               "），必须用 find_descriptor_slot_in_set(set, binding)；"
               "疑似调用点未随 DescriptorSlot.set 改造";
      }
      return nullptr;
    }
  }
  if (why != nullptr) why->clear();
  return find_descriptor_slot_in_set(slots, 0, binding);
}

}  // namespace magicblocks::resources
