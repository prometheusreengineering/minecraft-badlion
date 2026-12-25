@echo off
setlocal

rem ===========================================================================
rem  Prometheus Badlion launcher
rem ---------------------------------------------------------------------------
rem  Downloads the latest blunlock.dll from GitHub Releases, caches it in the
rem  shared Prometheus folder, and starts Lunar Client with it attached as a
rem  JVMTI agent. Run this instead of Lunar's own launcher: it self-updates the
rem  DLL on every launch, the way the prometheus-minecraft loader does.
rem
rem  Fully quit Lunar before running it, so the whole chain
rem  (Lunar -> Badlion launcher -> javaw) inherits JAVA_TOOL_OPTIONS.
rem
rem  Override any of these with an environment variable:
rem    BADLION_REPO   owner/repo to pull releases from
rem    LUNAR_EXE      path to Lunar Client.exe
rem    BLUNLOCK_DLL   use this local DLL and skip the download (development)
rem    PROMETHEUS_FOLDER   base data folder (same override the agent honours)
rem ===========================================================================

if not defined BADLION_REPO set "BADLION_REPO=prometheusreengineering/minecraft-badlion"
if not defined LUNAR_EXE    set "LUNAR_EXE=%LOCALAPPDATA%\Programs\Lunar Client\Lunar Client.exe"

rem --- cache location: the shared Prometheus folder's badlion\bin -------------
if defined PROMETHEUS_FOLDER (set "BASE=%PROMETHEUS_FOLDER%\badlion") else (set "BASE=%APPDATA%\.minecraft\prometheus\badlion")
set "BIN=%BASE%\bin"
set "DLL=%BIN%\blunlock.dll"
set "VERFILE=%BIN%\version.txt"
if not exist "%BIN%" mkdir "%BIN%" >nul 2>&1

rem --- development override: use a locally built DLL, skip the download --------
if defined BLUNLOCK_DLL (
    set "DLL=%BLUNLOCK_DLL%"
    echo [badlion] using local DLL "%BLUNLOCK_DLL%"
    goto launch
)

rem --- find the latest published release tag -----------------------------------
set "TAG="
for /f "tokens=2 delims=:, " %%a in ('curl -fsSL "https://api.github.com/repos/%BADLION_REPO%/releases/latest" 2^>nul ^| findstr "tag_name"') do set "TAG=%%~a"

if not defined TAG (
    echo [badlion] could not reach GitHub ^(offline, or no release published yet^).
    if exist "%DLL%" (echo [badlion] using cached DLL. & goto launch)
    echo [badlion] no cached DLL to fall back on, cannot launch.
    echo [badlion] build one with build.ps1 and set BLUNLOCK_DLL, or publish a release.
    pause
    exit /b 1
)

rem --- download only when the cached tag differs -------------------------------
set "HAVE="
if exist "%VERFILE%" set /p HAVE=<"%VERFILE%"
if /i "%HAVE%"=="%TAG%" if exist "%DLL%" (
    echo [badlion] up to date ^(%TAG%^).
    goto launch
)

echo [badlion] downloading blunlock.dll %TAG% ...
curl -fsSL -o "%DLL%.new" "https://github.com/%BADLION_REPO%/releases/latest/download/blunlock.dll"
if errorlevel 1 (
    echo [badlion] download failed.
    if exist "%DLL%.new" del "%DLL%.new" >nul 2>&1
    if exist "%DLL%" (echo [badlion] using cached DLL. & goto launch)
    pause
    exit /b 1
)
move /y "%DLL%.new" "%DLL%" >nul
if errorlevel 1 (
    echo [badlion] could not replace the cached DLL ^(is Lunar still running?^).
    if exist "%DLL%.new" del "%DLL%.new" >nul 2>&1
    if exist "%DLL%" (echo [badlion] using cached DLL. & goto launch)
    pause
    exit /b 1
)
> "%VERFILE%" echo %TAG%
echo [badlion] installed %TAG%.

:launch
if not exist "%LUNAR_EXE%" (
    echo [badlion] Lunar Client not found at "%LUNAR_EXE%".
    echo [badlion] set LUNAR_EXE to its path and retry.
    pause
    exit /b 1
)
rem quoted, or a space in the path (a Windows user name) splits the option and Java refuses to start
set JAVA_TOOL_OPTIONS=-agentpath:"%DLL%"
echo [badlion] starting Lunar with %JAVA_TOOL_OPTIONS%
start "" "%LUNAR_EXE%"
endlocal
