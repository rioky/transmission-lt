@echo off
rem Build transmission-lt.exe on Windows (MinGW clang, MinGW Makefiles).
rem
rem Usage:  build.bat
rem   Configures build-lt/ on first run (C:/MinGW, clang++), then
rem   rebuilds and copies the exe to the repo root for the installer.
setlocal
cd /d "%~dp0"

if not exist build-lt\CMakeCache.txt (
  echo ==^> Configuring build-lt...
  cmake -S . -B build-lt -G "MinGW Makefiles" ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_CXX_COMPILER=C:/MinGW/bin/clang++.exe ^
    -DCMAKE_C_COMPILER=C:/MinGW/bin/clang.exe || goto :fail
)
cmake --build build-lt --parallel || goto :fail
copy /Y build-lt\transmission-lt.exe .\transmission-lt.exe || goto :fail
echo Done. Desktop binary: transmission-lt.exe
exit /b 0

:fail
echo Build failed.
exit /b 1
