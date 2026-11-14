# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
lines[790]="    if (entry == nullptr || entry[0] == '\\0') continue;  // validate() 已拦"
lines[807]=""
lines[808]="  // 这里曾经是：push_stage_mask_ == 0 且 desc_.push_constant_bytes > 0 时，"
lines[809]="  // 把 stageFlags 退回 Vertex|Fragment 并打一条警告。理由是\"给非反射来源的模块留活路\"。"
lines[810]="  // 代价是声明了一段**没人拥有**的 [0,N) range，而引擎只对其中某些阶段推数据 ——"
lines[811]="  // 那些\"声明了却没人推\"的位，正是 VUID-vkCmdPushConstants-offset-01796 的病根。"
lines[812]="  //"
lines[813]="  // 反射成为唯一权威之后，\"bytes>0 但各阶段反射块全为 0\"没有任何合法成因："
lines[814]="  //   * 反射表查不到该入口 → validate() 早已以 Invalid 拦下（见上面的 push 契约检查）；"
lines[815]="  //   * 调用方多写了字节数   → 那本来就是调用方错了，该它改，不该这里替它兜。"
lines[816]="  // 于是改走下面的路：bytes 归零、pPushConstantRanges 成为 nullptr,"
lines[817]="  // 这是唯一不会撒谎的结果，并且大声留痕（不静默降级，见 D8）。"
lines[818]="  //"
lines[819]="  // 哈希必须覆盖附件形状：同一 desc 在\"有深度\"与\"无深度\"的 pass 里是两条不同的"
lines[820]="  // VkPipeline；若哈希相同，设备层的管线缓存会串用，命令流也会把两条管线混为一谈。"
lines[821]="  // 默认形状时 hash_pipeline_desc_with_shape 退化为 hash_pipeline_desc（向后一致）。"
io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")