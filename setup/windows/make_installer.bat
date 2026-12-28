@echo off
rem Build the Windows installer (Inno Setup 6) for transmission-lt.
rem
rem Usage:  setup\windows\make_installer.bat
rem   Builds transmission-lt.exe first if it is missing, then compiles
rem   setup.iss with ISCC, reading the version from
rem   packaging\arch\PKGBUILD. Output:
rem   dist\transmission-lt-<version>-setup_64bit.exe
rem
rem Requires Inno Setup 6 (iscc.exe), e.g.:
rem   winget install JRSoftware.InnoSetup
rem Override the compiler location with the ISC env var.
setlocal EnableDelayedExpansion
cd /d "%~dp0..\.."

for /f "tokens=2 delims==" %%a in ('findstr /C:"^pkgver=" packaging\arch\PKGBUILD') do set "VERSION=%%a"
if not defined VERSION (
  echo Could not read pkgver from packaging\arch\PKGBUILD.
  exit /b 1
)

if not exist transmission-lt.exe (
  echo ==^> transmission-lt.exe missing, building it first...
  call build.bat || exit /b 1
)

set "ISCC="
if defined ISC if exist "%ISC%\iscc.exe" set "ISCC=%ISC%\iscc.exe"
if not defined ISCC (
  where iscc >nul 2>&1 && set "ISCC=iscc"
)
if not defined ISCC if exist "%LOCALAPPDATA%\Programs\Inno Setup 6\iscc.exe" set "ISCC=%LOCALAPPDATA%\Programs\Inno Setup 6\iscc.exe"
if not defined ISCC if exist "%ProgramFiles(x86)%\Inno Setup 6\iscc.exe" set "ISCC=%ProgramFiles(x86)%\Inno Setup 6\iscc.exe"
if not defined ISCC if exist "%ProgramFiles%\Inno Setup 6\iscc.exe" set "ISCC=%ProgramFiles%\Inno Setup 6\iscc.exe"
if not defined ISCC (
  echo Inno Setup 6 not found. Install it with: winget install JRSoftware.InnoSetup
  echo ^(or set ISC to the Inno Setup directory^)
  exit /b 1
)

echo ==^> "%ISCC%" /DAppVersion=%VERSION% setup\windows\setup.iss
"%ISCC%" /DAppVersion=%VERSION% setup\windows\setup.iss || exit /b 1
echo Installer: dist\transmission-lt-%VERSION%-setup_64bit.exe
exit /b 0
