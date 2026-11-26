@echo off
rem Builds QianSheng.exe with Visual Studio 2019/2022 (Desktop development with C++) and CMake.
cmake -S . -B build-msvc -A x64 || goto :err
cmake --build build-msvc --config Release || goto :err
echo.
echo Done: build-msvc\Release\QianSheng.exe
exit /b 0
:err
echo Build failed.
exit /b 1
