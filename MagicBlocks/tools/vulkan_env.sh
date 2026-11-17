#!/usr/bin/env bash
# Linux / macOS:校验本机 Vulkan 环境，只接受硬件 GPU。
# 用法:  source tools/vulkan_env.sh
#
# 本项目不做软件光栅回退：没有可用的硬件 Vulkan 设备就直接失败，
# 而不是把测试悄悄跑到 lavapipe / llvmpipe 上、让「跑绿了」变成假象。
#
# 本脚本不设置、不覆盖任何 ICD 选择变量，只读检验并报告结果。

set -u

if ! command -v vulkaninfo >/dev/null 2>&1; then
    echo "找不到 vulkaninfo。请安装:" >&2
    echo "  Debian/Ubuntu: sudo apt install vulkan-tools" >&2
    echo "  Fedora:        sudo dnf install vulkan-tools" >&2
    return 1 2>/dev/null || exit 1
fi

devices="$(vulkaninfo --summary 2>&1 | grep -E 'deviceType[[:space:]]*=' || true)"
echo "Vulkan 物理设备:"
echo "$devices"

if ! echo "$devices" | grep -qv 'PHYSICAL_DEVICE_TYPE_CPU'; then
    echo "未找到硬件 Vulkan 设备，本项目不提供软件光栅回退" >&2
    return 1 2>/dev/null || exit 1
fi

echo "验证: MagicBlocks/build/magicblocks-l0-cli device"
