@echo off
set no_proxy=
set NO_PROXY=
set http_proxy=
set HTTP_PROXY=
set https_proxy=
set HTTPS_PROXY=
set all_proxy=
set ALL_PROXY=
cd /d E:\source_code\Vector_312\Vector
cmake -S . -B build_p -G "Visual Studio 17 2022" -A x64 -DCMAKE_BUILD_TYPE=Release > build_p_cfg.log 2>&1
echo CFG_EXIT=%ERRORLEVEL% >> build_p_cfg.log
cmake --build build_p --config Release --target Program > build_p_build.log 2>&1
echo BUILD_EXIT=%ERRORLEVEL% >> build_p_build.log
