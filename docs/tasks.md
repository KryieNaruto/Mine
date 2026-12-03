# 任务看板（自动生成，勿手改）

> 唯一写入方式：`python3 tools/tasks.py <add|claim|set|board>`
> 详情：`docs/tasks/<ID>.md`

## MB

| ID | 任务 | 状态 | 基线 | 负责人 | 提交 |
|---|---|---|---|---|---|
| MB1 | 引擎渲染节拍支持帧率上限（60–240，默认 120） | done | main | claude | 16c309e |
| MB11 | HDR 天空盒显示校准：同源 PNG 标定曝光 + 全立方体连续性 | review | main | claude | 4c42ac5 |
| MB12 | 天空盒面边接缝：离屏 GPU 用例复现与修复 | review | main | claude | 00ccaf7 |
| MB13 | 立方体贴图反查表忽略 id：所有 cube 绑定都解析到最后一个 cube | done | main | claude | c945c6d |
| MB14 | 天空方向矩阵乘法顺序反了：inv_proj*inv_view 应为 inv_view*inv_proj | done | main | claude | c80b7ba |
| MB15 | 天空盒第二次及以后切换失败：create_cube_map_from_pixels 未预取 Staging 页 | done | main | claude | 784f7f4 |
| MB16 | 天空盒与模型旋转不一致：record_pbr_scene 重建天空相机时把 up 写死为世界 Y | done | main | claude | 7dfb4f7 |
| MB17 | 旋转方式两种：环绕（相机转）与旋转模型（相机不动） | done | main | claude | a6dcf4f |
| MB18 | 旋转手感：环绕改转台式、旋转模型改视角轴（左乘+共轭） | done | main | claude | 0263fc1 |
| MB19 | 天空盒显示归一：按 99% 分位亮度封顶曝光，避免亮天空整片裁白；IBL 仍用原始浮点源 | done | main | claude | fbed936 |
| MB2 | 帧率上限设置界面与跨启动记忆 | done | main | claude | 1b3eba0 |
| MB20 | 旋转模型模式：水平/双指旋转方向与手指相反（符号反了） | done | main | claude | 88a4c58 |
| MB21 | 旋转模型模式上下方向颠倒：pitch 也要取反（整体取逆） | done | main | claude | d89f024 |
| MB22 | 无天空盒时模型纯白：中性灰 IBL 在环境强度 3.0 下饱和；改为黑 IBL 且启动默认加载天空盒 | done | main | claude | a5ac560 |
| MB23 | 材质面板基色亮度滑条拖到 0 后锁死，且标签易被误认为 IBL 亮度 | review | main | claude | a64d434 |
| MB24 | 旋转模型模式亮面过曝：PBR 顶点法线未随模型旋转，背光面被当成受光面 | doing | main | claude | — |
| MB3 | 帧率上限真机/AVD 验证与证据 | done | main | claude | 4bc08cb |
| MB4 | 修复天空盒选择失败：反射系统把同号异类 binding 误判为自相矛盾 | review | main | claude | 9e414e7 |
| MB5 | 接入 EXR 派生的 Radiance HDR 资产与 RGBE 解码 | review | main | claude | 536cd44 |
| MB6 | 天空盒显示改为从 HDR 环境生成并走现有 SkyPass 反射管线 | review | main | claude | 1b95246 |
| MB7 | IBL 辐照度/预滤波改从 HDR 输入计算并保留高频 | review | main | claude | a95ab19 |
| MB8 | HDR 天空盒与 IBL 按中位亮度自动曝光 | review | main | claude | fadfff3 |
| MB9 | 抽象 SkyBox 类：HDR → 六面显示贴图 + IBL | review | main | claude | dec47e2 |

统计：todo 0 / doing 1 / review 9 / done 13
分类：MB doing 1
