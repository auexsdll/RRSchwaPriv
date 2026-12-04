@echo off
setlocal
cd /d "%~dp0"

rem Standalone cleanup/repair tool: SchwaRepair.exe.
rem Double-clicked it scans and repairs the driver leftovers; --scan only
rem reports. Nothing else in the project depends on it.

set "VS="
for %%P in (
    "C:\Program Files\Microsoft Visual Studio\18\Community"
    "C:\Program Files\Microsoft Visual Studio\18\Professional"
    "C:\Program Files\Microsoft Visual Studio\2022\Community"
    "C:\Program Files\Microsoft Visual Studio\2022\Professional"
    "C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
    "C:\Program Files\Microsoft Visual Studio\2022\BuildTools"
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\Community"
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\Professional"
) do if not defined VS if exist "%%~P\VC\Auxiliary\Build\vcvars64.bat" set "VS=%%~P"
if not defined VS (
    echo [ERROR] vcvars64.bat not found - install the VS C++ workload or update the detection list.
    exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 ( echo VCVARS_FAIL & exit /b 1 )

rem --- TEK VERSION KAYNAGI: schwa_version.h ---
rem repair.manifest'i schwa_version.h'daki SCHWA_VERSION'dan senkronize et.
powershell -ExecutionPolicy Bypass -File sync_repair_version.ps1 || goto fail

set "CFLAGS=/nologo /O2 /W3 /MT /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS"
set "LFLAGS=/nologo /SUBSYSTEM:WINDOWS /MACHINE:X64 /MANIFEST:EMBED /MANIFESTINPUT:repair.manifest"
set "LIBS=user32.lib gdi32.lib advapi32.lib comctl32.lib bcrypt.lib shell32.lib"

cl %CFLAGS% /c repair_tool.c /Fo:schwa_repair.obj || goto fail
link %LFLAGS% /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'" /OUT:SchwaRepair.exe schwa_repair.obj %LIBS% || goto fail

if not exist "..\dist\final_two_exe" mkdir "..\dist\final_two_exe"
copy /Y SchwaRepair.exe "..\dist\final_two_exe\SchwaRepair.exe" >nul || goto fail
del /q schwa_repair.obj 2>nul
echo BUILD_OK -^> ..\dist\final_two_exe\SchwaRepair.exe
exit /b 0

:fail
echo BUILD_FAIL
exit /b 1
