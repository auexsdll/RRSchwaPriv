@echo off
setlocal
cd /d "%~dp0"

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

for %%F in ("..\1_run\kd2.exe" "..\1_run\kernel-mode.sys" "RobRunPort.next.exe" "..\1_run\WebView2Loader.dll" "rr_item_agent.dll") do (
    if not exist %%F (echo [ERROR] missing %%~F & exit /b 1)
)

set "CFLAGS=/nologo /O2 /W3 /MT /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS"
set "LFLAGS=/nologo /SUBSYSTEM:WINDOWS /MACHINE:X64 /MANIFEST:EMBED /MANIFESTINPUT:aio.manifest"
set "LIBS=user32.lib gdi32.lib advapi32.lib comctl32.lib bcrypt.lib winmm.lib"

if not exist license_secret.h (
    echo [ERROR] license_secret.h is missing.
    echo         copy license_secret.example.h license_secret.h
    echo         then set a long random secret in it.
    exit /b 1
)

rc /nologo /dRR_DRIVER_ONLY /fo schwa_driver.res aio_launcher.rc || goto fail
cl %CFLAGS% /DRR_DRIVER_ONLY /c aio_launcher.c /Fo:schwa_driver.obj || goto fail
cl %CFLAGS% /c aio_license.c /Fo:schwa_license.obj || goto fail
cl %CFLAGS% /c aio_update.c /Fo:schwa_update.obj || goto fail
cl %CFLAGS% /c aio_platform.c /Fo:schwa_platform.obj || goto fail
link %LFLAGS% /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'" /OUT:SchwaDriver.exe schwa_driver.obj schwa_license.obj schwa_update.obj schwa_platform.obj schwa_driver.res %LIBS% winhttp.lib || goto fail

rc /nologo /dRR_OVERLAY_ONLY /fo schwa_priv.res aio_launcher.rc || goto fail
cl %CFLAGS% /DRR_OVERLAY_ONLY /c aio_launcher.c /Fo:schwa_priv.obj || goto fail
link %LFLAGS% /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'" /OUT:SchwaPriv.exe schwa_priv.obj schwa_license.obj schwa_update.obj schwa_platform.obj schwa_priv.res %LIBS% winhttp.lib || goto fail

if not exist "..\dist\final_two_exe" mkdir "..\dist\final_two_exe"
copy /Y SchwaDriver.exe "..\dist\final_two_exe\SchwaDriver.exe" >nul || goto fail
copy /Y SchwaPriv.exe "..\dist\final_two_exe\SchwaPriv.exe" >nul || goto fail
del /q schwa_driver.obj schwa_driver.res schwa_priv.obj schwa_priv.res schwa_license.obj schwa_update.obj schwa_platform.obj 2>nul
echo BUILD_OK -^> ..\dist\final_two_exe\SchwaDriver.exe and SchwaPriv.exe
exit /b 0

:fail
echo BUILD_FAIL
exit /b 1
