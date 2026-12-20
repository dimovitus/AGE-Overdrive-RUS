@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
if errorlevel 1 exit /b 1
cd /d "%~dp0"
cl.exe /nologo /std:c++17 /O2 /Oi /GL /MT /EHa /DNDEBUG /DD3D8TO9NOLOG /DWIN32 /LD source\*.cpp d3d9.lib user32.lib gdi32.lib shell32.lib winmm.lib /link /LTCG /OPT:REF /OPT:ICF /DEF:res\d3d8.def /OUT:"%~dp0d3d8.dll"
if errorlevel 1 exit /b 1
echo Built d3d8.dll successfully.
