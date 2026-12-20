# Build blunlock.dll with MSVC against Badlion's bundled JDK 21 headers.
# Usage: ./build.ps1 [-Jdk <path>] [-Out <dll>]
param(
  [string]$Jdk = "$env:APPDATA\Badlion Client\Data\jdk-21.0.2",
  [string]$Src = "$PSScriptRoot\src\blunlock.c",
  [string]$Out = "$PSScriptRoot\blunlock.dll"
)

$vcvars = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found; adjust the path in build.ps1" }
if (-not (Test-Path "$Jdk\include\jvmti.h")) { throw "JDK headers not found at $Jdk\include" }

$cmd = "call `"$vcvars`" >nul && cl /LD /O2 /nologo /W3 /D_CRT_SECURE_NO_WARNINGS `"$Src`" /I`"$Jdk\include`" /I`"$Jdk\include\win32`" /Fe:`"$Out`""
cmd.exe /c $cmd
if ($LASTEXITCODE -eq 0) { Write-Host "Built $Out" } else { throw "build failed" }
