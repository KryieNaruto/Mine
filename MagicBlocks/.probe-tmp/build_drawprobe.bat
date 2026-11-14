@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
cd /d E:\workspace\myspace\Mine\MagicBlocks
cl /nologo /utf-8 /std:c++20 /EHsc /MD ^
 /IE:\workspace\myspace\Mine\MagicBlocks\include ^
 /IE:\workspace\myspace\Mine\MagicBlocks\src ^
 /IE:\workspace\myspace\Mine\MagicBlocks\build-main ^
 /IE:\workspace\myspace\Mine\third_party\_install\vma-v3.5.0\release\include ^
 /IE:\workspace\myspace\Mine\MagicBlocks\shaders\generated ^
 /external:IE:\env\VulkanSDK\1.4.357.0\Include /external:W0 ^
 .probe-tmp\drawprobe.cpp build-main\magicblocks.lib ^
 E:\env\VulkanSDK\1.4.357.0\Lib\vulkan-1.lib ^
 E:\workspace\myspace\Mine\third_party\_install\libtess2-v1.0.2\release\lib\tess2.lib ^
 kernel32.lib user32.lib gdi32.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib ^
 /Fe:.probe-tmp\drawprobe.exe /Fo:.probe-tmp\dp.obj
