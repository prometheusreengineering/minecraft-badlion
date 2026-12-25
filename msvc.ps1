# Shared by build.ps1 and test.ps1: runs a command line with MSVC's environment set up.

function Invoke-Msvc([string]$Command) {
  if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
    # MSVC already on PATH (a Developer prompt, or CI's msvc-dev-cmd).
    # "cd ." so the command never starts with a quote: cmd /c would strip that one and the last.
    cmd.exe /c "cd . && $Command"
  } else {
    # Find Visual Studio's vcvars64.bat via vswhere (any edition).
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { throw "Visual Studio not found; install the C++ build tools or run from a Developer prompt" }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) { throw "No Visual Studio install with the C++ tools found" }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found under $vsPath" }
    cmd.exe /c "call `"$vcvars`" >nul 2>nul && $Command"
  }
}
