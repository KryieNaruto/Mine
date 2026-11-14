@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
cd /d E:\workspace\myspace\Mine\MagicBlocks
ninja -C %1 %2 %3 %4
