@echo off
setlocal
cd /d "%~dp0"
where cl.exe >nul 2>nul || (echo Open an x64 Visual Studio Developer Command Prompt first. & exit /b 1)
if not exist build mkdir build
if not exist dist\plugins mkdir dist\plugins
pushd build
cl /nologo /O2 /MT /c /I"..\third_party\minhook\include" ..\third_party\minhook\src\buffer.c ..\third_party\minhook\src\hook.c ..\third_party\minhook\src\trampoline.c ..\third_party\minhook\src\hde\hde64.c
if errorlevel 1 goto failed
lib /nologo /OUT:minhook.lib buffer.obj hook.obj trampoline.obj hde64.obj
if errorlevel 1 goto failed
rc /nologo /fo version.res ..\src\version.rc
if errorlevel 1 goto failed
cl /nologo /W4 /O2 /MT /EHsc /std:c++20 /utf-8 /LD /I"..\third_party\vise" /I"..\third_party\minhook\include" ..\src\MoreSaveSlots.cpp ..\src\MoreSaveSlotsUI.cpp minhook.lib version.res /link /OUT:MoreSaveSlots.asi gdi32.lib user32.lib
if errorlevel 1 goto failed
copy /Y MoreSaveSlots.asi ..\dist\plugins\ >nul
popd
exit /b 0
:failed
popd
exit /b 1
