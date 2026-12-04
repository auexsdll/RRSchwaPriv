@echo off
setlocal
cd /d "%~dp0"

rem ========================================================================
rem build_all.bat - SchwaDriver.exe, SchwaPriv.exe ve SchwaRepair.exe'i
rem                 tek seferde derler.
rem
rem Tek version kaynagi: schwa_version.h (SCHWA_VERSION)
rem Her exe bu dosyadan versiyonunu alir, bu ucunde her zaman ayni sursunda.
rem ========================================================================

echo [1/3] Overlay derleniyor (RobRunPort.exe) ...
call build_port.bat || goto fail

echo [2/3] SchwaDriver.exe + SchwaPriv.exe derleniyor ...
call build_release_pair.bat || goto fail

echo [3/3] SchwaRepair.exe derleniyor ...
call build_repair.bat || goto fail

echo.
echo ========================================================================
echo BUILD_ALL_OK - Tum uygulama surumu: schwa_version.h (SCHWA_VERSION)
echo ========================================================================
exit /b 0

:fail
echo.
echo BUILD_ALL_FAIL
exit /b 1
