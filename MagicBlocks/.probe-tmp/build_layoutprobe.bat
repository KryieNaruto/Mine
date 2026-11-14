@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
cd /d E:\workspace\myspace\Mine\MagicBlocks
cl /nologo /utf-8 /std:c++20 /EHsc /MD /I include /I src /I build-main\include .probe-tmp\layoutprobe.cpp build-main\magicblocks.lib /Fe:.probe-tmp\layoutprobe.exe /Fo:.probe-tmp\lp.obj
