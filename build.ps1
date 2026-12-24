# Build blunlock.dll with MSVC against JDK 21 headers.
# Usage: ./build.ps1 [-Jdk <path>] [-Out <dll>]
# Any JDK 21 works; the default is the one Badlion bundles. CI passes -Jdk $JAVA_HOME.
param(
  [string]$Jdk = "$env:APPDATA\Badlion Client\Data\jdk-21.0.2",
  [string]$Src = "$PSScriptRoot\src\blunlock.c",
  [string]$Out = "$PSScriptRoot\blunlock.dll"
)

if (-not (Test-Path "$Jdk\include\jvmti.h")) { throw "JDK headers not found at $Jdk\include; pass -Jdk <jdk-21-with-include\jvmti.h>" }

$cl = "cl /LD /O2 /nologo /W3 /D_CRT_SECURE_NO_WARNINGS `"$Src`" /I`"$Jdk\include`" /I`"$Jdk\include\win32`" /Fe:`"$Out`""

if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
  # MSVC already on PATH (a Developer prompt, or CI's msvc-dev-cmd).
  cmd.exe /c $cl
} else {
  # Find Visual Studio's vcvars64.bat via vswhere (any edition).
  $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
  if (-not (Test-Path $vswhere)) { throw "Visual Studio not found; install the C++ build tools or run from a Developer prompt" }
  $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  if (-not $vsPath) { throw "No Visual Studio install with the C++ tools found" }
  $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
  if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found under $vsPath" }
  cmd.exe /c "call `"$vcvars`" >nul && $cl"
}

if ($LASTEXITCODE -eq 0) { Write-Host "Built $Out" } else { throw "build failed" }
