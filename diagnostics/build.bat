@echo off
setlocal
pushd "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
  echo vcvars64.bat failed
  exit /b 1
)
cl /nologo /EHsc /MT /W3 /O2 /Fe:gap_test.exe /Fo:gap_test.obj gap_test.cpp ^
   user32.lib gdi32.lib /link /SUBSYSTEM:WINDOWS /ENTRY:wWinMainCRTStartup
set ERR=%ERRORLEVEL%
del /q gap_test.obj 2>nul
popd
exit /b %ERR%
