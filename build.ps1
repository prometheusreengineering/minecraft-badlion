# Build blunlock.dll with MSVC against JDK 21 headers.
# Usage: ./build.ps1 [-Jdk <path>] [-Out <dll>]
# Any JDK 21 works; the default is the one Badlion bundles. CI passes -Jdk $JAVA_HOME.
param(
  [string]$Jdk = "$env:APPDATA\Badlion Client\Data\jdk-21.0.2",
  [string]$Src = "$PSScriptRoot\src\blunlock.c",
  [string]$Out = "$PSScriptRoot\blunlock.dll"
)

. "$PSScriptRoot\msvc.ps1"

if (-not (Test-Path "$Jdk\include\jvmti.h")) { throw "JDK headers not found at $Jdk\include; pass -Jdk <jdk-21-with-include\jvmti.h>" }

Invoke-Msvc "cl /LD /O2 /nologo /W3 /D_CRT_SECURE_NO_WARNINGS `"$Src`" /I`"$Jdk\include`" /I`"$Jdk\include\win32`" /Fe:`"$Out`""

if ($LASTEXITCODE -eq 0) { Write-Host "Built $Out" } else { throw "build failed" }
