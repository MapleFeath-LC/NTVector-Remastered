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
cmake --build build --config Release --target Program > build_last.log 2>&1
echo EXIT=%ERRORLEVEL% >> build_last.log
