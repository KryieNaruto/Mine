# -*- coding: utf-8 -*-
import io
P=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(P,"rb").read().decode("utf-8").replace("\r\n","\n").split("\n")
lines[952]="  // VkRenderPass ... and VkRenderPass ... (2 != 1)`(VUID-vkCmdDraw-renderPass-02684)。"
lines[996]='  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateRenderPass(管线)", r));'
lines[1150]="  // 不再看 sampled_texture_slots —— 新模型那个值恒为 0，按它判会漏建 set。"
io.open(P,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")