# Checks the agent in the real Badlion Client, before a release or after a Badlion update. CI can't: Badlion's classes
# only decrypt under its own launcher, signed in to an account.
# Usage: ./check-game.ps1 [-Dll <blunlock.dll>] [-Minutes <how long to wait>]
#
# Starts Lunar through launch.bat with your build (./build.ps1 first), waits while you start Badlion from it, and reads
# what the agent logs to _unlock.log. It uses your real data folder and changes nothing in it itself.
param(
  [string]$Dll = "$PSScriptRoot\blunlock.dll",
  [int]$Minutes = 10
)

$ErrorActionPreference = "Stop"
if (-not (Test-Path $Dll)) { throw "$Dll not found: run ./build.ps1 first, or pass -Dll" }
$running = Get-Process -Name "Lunar Client", "Badlion Client" -ErrorAction SilentlyContinue
if ($running) { throw "Quit Lunar fully first (tray icon too): a running launcher wouldn't pass the agent on" }

$base = if ($env:PROMETHEUS_FOLDER) { $env:PROMETHEUS_FOLDER } else { "$env:APPDATA\.minecraft\prometheus" }
$data = "$base\badlion"
$log = "$data\_unlock.log"

# What the agent should say it restored. It keeps one item per type, which is how it saves them too.
$equipped = 0
if (Test-Path "$data\equipped.txt") { $equipped = @(Get-Content "$data\equipped.txt" | Where-Object { $_ -match "^\s*-?\d" }).Count }
$settings = @(Get-ChildItem "$data\settings" -Filter *.json -ErrorAction SilentlyContinue).Count

$checks = [ordered]@{
  "the agent started"                                                    = "^armed$"
  "it restored $equipped equipped cosmetic(s) and $settings setting(s)"  = "\b$equipped equipped, $settings settings restored"
  "getAvailableCosmetics is hooked"                                      = "^hooked getAvailableCosmetics$"
  "getStoreItems is hooked"                                              = "^hooked getStoreItems$"
  "getWebPermissions is hooked"                                          = "^hooked getWebPermissions$"
  "the catalog was built from the game's cosmetics.json"                 = "^catalog: built from cosmetics\.json"
  "the client got the full list"                                         = "^getAvailableCosmetics -> merged catalog"
  "Premium+ was granted"                                                 = "^premium: granted"
}
$problems = "failed|could not|threw, ignored|list is null"

# Only this launch's lines: the log is appended to.
$skip = if (Test-Path $log) { @(Get-Content $log).Count } else { 0 }
function Read-NewLines { if (Test-Path $log) { @(Get-Content $log | Select-Object -Skip $skip) } else { @() } }

$before = $env:BLUNLOCK_DLL
$env:BLUNLOCK_DLL = (Resolve-Path $Dll).Path
try { & "$PSScriptRoot\launch.bat" } finally { $env:BLUNLOCK_DLL = $before }
if ($LASTEXITCODE -ne 0) { throw "launch.bat failed" }

Write-Host "Start Badlion from Lunar and wait for the main menu. Checking for up to $Minutes minutes..."
$deadline = (Get-Date).AddMinutes($Minutes)
do {
  Start-Sleep -Seconds 2
  $lines = Read-NewLines
  $missing = @($checks.Keys | Where-Object { -not ($lines -match $checks[$_]) })
} while ($missing -and (Get-Date) -lt $deadline)

foreach ($check in $checks.Keys) {
  if ($missing -contains $check) { Write-Host "FAILED  $check" } else { Write-Host "ok      $check" }
}
$odd = @($lines -match $problems)
if ($odd) {
  Write-Host "`nThe agent also logged:"
  $odd | Select-Object -Unique | ForEach-Object { Write-Host "  $_" }
}
if ($missing) {
  Write-Host "`nFAILED. The whole log: $log"
  exit 1
}
Write-Host "`nThe agent works in this client. Still yours to look at, the log can't tell:"
Write-Host "  - what you wore last time is on your player, with its settings"
Write-Host "  - a cosmetic you equip now shows, and is still there after a restart"
exit 0
