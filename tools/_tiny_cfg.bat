@echo off
set no_proxy=
set NO_PROXY=
set http_proxy=
set HTTP_PROXY=
set https_proxy=
set HTTPS_PROXY=
cd /d E:\source_code\Vector_312\Vector
cmake -S tiny_p -B tiny_p\out -G "Visual Studio 17 2022" -A x64 > tiny_cfg.log 2>&1
echo CFG_EXIT=%ERRORLEVEL% >> tiny_cfg.log
