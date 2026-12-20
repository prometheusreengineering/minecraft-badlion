# Launch Lunar's launcher (which starts Badlion) with the unlock agent attached.
# Fully quit Lunar first, then run this from a fresh PowerShell so the whole
# chain (Lunar -> Badlion launcher -> javaw) inherits JAVA_TOOL_OPTIONS.
param(
  [string]$Dll   = "$PSScriptRoot\blunlock.dll",
  [string]$State = "$PSScriptRoot",
  [string]$Lunar = "$env:LOCALAPPDATA\Programs\Lunar Client\Lunar Client.exe"
)

if (-not (Test-Path $Dll))   { throw "blunlock.dll not found; run ./build.ps1 first" }
if (-not (Test-Path $Lunar)) { throw "Lunar launcher not found at $Lunar" }

$env:JAVA_TOOL_OPTIONS = "-agentpath:$Dll=$State"
Write-Host "JAVA_TOOL_OPTIONS = $env:JAVA_TOOL_OPTIONS"
& $Lunar
