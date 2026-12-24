@echo off
setlocal
cd /d "%~dp0.."
where cl.exe >nul 2>nul || (echo Open an x64 Visual Studio Developer Command Prompt first. & exit /b 1)
if not exist build\tests\data mkdir build\tests\data
pushd build\tests
cl /nologo /O2 /MT /EHsc /std:c++20 /utf-8 /I"..\..\third_party\vise" /I"..\..\third_party\minhook\include" ..\..\tests\BankTests.cpp ..\minhook.lib /Fe:BankTests.exe /link user32.lib || (popd & exit /b 1)
set "LARP_DATA_DIR=%CD%\data"
set FAILED=0
for %%m in (delete esc escorder stop quarantine late badmenu refused conflict) do (.\BankTests.exe %%m || set FAILED=1)
.\BankTests.exe badbank
if not errorlevel 73 set FAILED=1
popd
if %FAILED%==0 (echo ALL TESTS PASSED) else (echo TESTS FAILED)
exit /b %FAILED%
