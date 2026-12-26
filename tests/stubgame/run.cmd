@echo off
rem The stub game on Windows: runs stubgame.exe headless on the cpu backend, then on Vulkan, into
rem out\cpu and out\vulkan (tests/stubgame/run.sh's settings). It judges nothing: copy out\ back
rem and run tests/stubgame/check_win.sh on it. Made into a package by tools/ci/win.sh.
setlocal
pushd "%~dp0" || exit /b 1
call settings.cmd
if exist out rd /s /q out
if exist out echo stubgame: cannot remove the old out folder& exit /b 1
set RECOMP_HEADLESS=1
set RECOMP_PB_EXEC=1
set RECOMP_KERNEL_LOG_BUDGET=1000000
set RECOMP_SEH=1
mkdir out\cpu\save || exit /b 1
echo %STUBGAME_RUN_VULKAN% > out\vulkan-planned.txt

set RECOMP_PB_BACKEND=cpu
set RECOMP_DEBUG=fb_dump=out/cpu/frame_,fb_dump_flips=1
stubgame.exe --game-dir game --save-dir out\cpu\save > out\cpu\log.txt 2>&1
echo %errorlevel% > out\cpu\exit.txt

if "%STUBGAME_RUN_VULKAN%"=="0" goto done
mkdir out\vulkan\save || exit /b 1
set RECOMP_PB_BACKEND=vulkan
set RECOMP_DEBUG=fb_dump=out/vulkan/frame_,fb_dump_at=0-9
stubgame.exe --game-dir game --save-dir out\vulkan\save > out\vulkan\log.txt 2>&1
echo %errorlevel% > out\vulkan\exit.txt

:done
echo stubgame: ran; check out\ with tests/stubgame/check_win.sh
exit /b 0
