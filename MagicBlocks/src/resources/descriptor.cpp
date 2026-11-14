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
    if (s.kind != DescriptorKind::Texture2D && s.kind != DescriptorKind::Cube) {
      return fail("descriptorSlots[" + std::to_string(i) + "].kind 不是合法枚举值(" +
                  std::to_string(static_cast<int>(s.kind)) + ")");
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
