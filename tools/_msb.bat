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
"C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" application.sln /p:Configuration=Release /p:Platform=x64 /m /v:m > msb.log 2>&1
echo MSB_EXIT=%ERRORLEVEL% >> msb.log
