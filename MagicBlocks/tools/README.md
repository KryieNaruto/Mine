# MagicBlocks\tools\ 说明

**门禁脚本在仓库根的 `tools/`，不在本目录。**

本目录只放 MagicBlocks 子项目自己的工具：

| 文件 | 用途 |
|---|---|
| `build.ps1` | 历史 Windows 构建入口（导入 `vcvars64`）；当前 Ubuntu 环境不使用 |
| `run_tests.ps1` | 历史 Windows 测试入口；当前 Ubuntu 用 `ctest --test-dir MagicBlocks/build` |
| `png_inspect.py` | PNG 像素分析（纯标准库） |
| `check_png_content.py` | PNG 内容检查 |
| `verify_model_renders.py` | 模型渲染像素断言 |
| `fetch-assets.ps1` | 历史 Windows 资源获取脚本（依赖 PowerShell，当前未安装） |
| `vulkan_env.sh` | Ubuntu：校验本机 Vulkan 硬件设备（无软件光栅回退） |
| `vulkan_env.ps1` | 历史 Windows 校验脚本（依赖 PowerShell，当前未安装） |

当前环境 `cmake` 4.5.1 / `ninja` 1.13.2 已由 pipx 提供（`~/.local/bin`），版本兼容性以实测为准；
`pwsh` 未安装（迁移待补齐）。构建入口为 `cmake -S MagicBlocks -B MagicBlocks/build -G Ninja`。

## 门禁脚本在哪

```bash
/home/qiansenwei/workspace/Mine/tools/check_*.py
```

| 门禁 | 脚本 |
|---|---|
| G1 无几何着色器 | `check_no_geometry_shader.py` |
| G3 分层纯度 | `check_layer_purity.py` |
| G4 零裸分配 | `check_no_raw_alloc.py` |
| G6 热路径零分配 | `check_l3_no_alloc_in_hotpath.py` |
| G7 无玩法名 | `check_l3_no_gameplay_names.py` |
| G8 命令对齐 | `check_l3_command_parity.py` |
| R1 离屏优先 | `check_offscreen_first.py` |
| UIG1 零回读 | `check_ui_no_readback.py` |
| UIG2 单次提交 | `check_ui_single_submit.py` |
| L2 无时钟 | `check_scene_no_clock.py` |
| deps-tests | `check_deps_tests.py` |

运行方式（`--root` 默认就是 `Mine\MagicBlocks\`，即主树）：

```bash
cd /home/qiansenwei/workspace/Mine
python3 tools/check_layer_purity.py
```

## 为什么写这个文件

2026-11-11 曾因 `MagicBlocks\tools\` 与 `Mine\tools\` **同名不同层**，
误判为「主树没有门禁脚本」，浪费了一轮排查。

**排查「某物不存在」时，必须用一个「应该存在」的正例做对照**
（例如：默认 root 扫描 206 个文件 vs worktree root 扫描 160 个文件），
不要只查一个目录就下结论。
