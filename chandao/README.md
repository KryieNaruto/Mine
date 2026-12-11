# 禅道

最小可运行的 Qt 桌面窗口项目（CMake + GCC/g++）。根工程名为 `chandao`，可执行目标为 `main`。

本仓库自 2026-08 起作为 Mine 工作空间的子项目维护（来源：独立仓库 KryieNaruto/chandao，已归档）。

## 目录

- `main/`：源码与子工程
- `plan/`：计划文档
- `_build/`：CMake 构建目录（不入库）
- `_install/`：安装输出，验收目标为 `_install/main`（不入库）

## 构建（Ubuntu）

`cmake` 4.5.1（pipx，`~/.local/bin`）已可用；当前环境**未安装 Qt 6 开发套件（迁移待补齐）**，
需先补齐：

```bash
tools/setup-env.sh        # 补齐用户级系统依赖
```

将 `<Qt路径>` 换成本机 Qt 6 套件目录（例如系统 Qt 的
`/usr/lib/x86_64-linux-gnu/cmake/Qt6`）：

```bash
cmake -S . -B _build \
  -DCMAKE_INSTALL_PREFIX="_install" \
  -DCMAKE_PREFIX_PATH="<Qt路径>"

cmake --build _build --config Release
cmake --install _build --config Release
```

`windeployqt` 只在 Windows 构建中启用；Linux 安装产物直接是 `_install/main`。

用编辑器打开根目录 `CMakeLists.txt`，或在 Qt Creator 中导入该工程。
