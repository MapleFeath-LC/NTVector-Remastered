@echo off
cd /d E:\source_code\Vector_312\Vector
echo test > application\x64\Release\Program.tlog\Program.lastbuildstate
echo TLOG=%ERRORLEVEL%
type application\x64\Release\Program.tlog\Program.lastbuildstate
del build\_t_cmd.txt
echo DEL=%ERRORLEVEL%
