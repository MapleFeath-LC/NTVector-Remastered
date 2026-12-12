@echo off
cd /d E:\source_code\Vector_312\Vector
echo hi > build\_t_cmd.txt
echo CMD_BUILD=%ERRORLEVEL%
echo hi > application\_t_cmd.txt
echo CMD_APP=%ERRORLEVEL%
whoami /groups | findstr /i "Mandatory"
