# Tests the agent: the unit tests (tests/unit), then blunlock.dll in a real JVM against a fake Wrapper (tests/agent).
# Usage: ./test.ps1 [-Jdk <path>] [-Dll <blunlock.dll>] [-Coverage] [-Llvm <bin folder>]
#
# Results go to tests/out: results/*.xml (JUnit) and, with -Coverage, coverage/{unit,agent}.info (LCOV).
# -Dll tests that DLL instead of building one. -Coverage builds with clang-cl, which measures it: it needs LLVM's
# clang-cl, llvm-profdata and llvm-cov on PATH or in -Llvm. Without it, MSVC's AddressSanitizer checks the unit tests.
param(
  [string]$Jdk = "$env:APPDATA\Badlion Client\Data\jdk-21.0.2",
  [string]$Dll,
  [switch]$Coverage,
  [string]$Llvm
)

$ErrorActionPreference = "Stop"
. "$PSScriptRoot\msvc.ps1"

$src = "$PSScriptRoot\src"
$tests = "$PSScriptRoot\tests"
$out = "$tests\out"
$failed = @()

foreach ($file in "include\jvmti.h", "bin\javac.exe") {
  if (-not (Test-Path "$Jdk\$file")) { throw "$Jdk\$file not found; pass -Jdk <jdk-21>" }
}
if ($Coverage -and $Dll) { throw "-Coverage builds its own DLL: it can't measure the one -Dll names" }
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
foreach ($folder in "bin", "obj", "classes", "results", "coverage", "work\unit") {
  New-Item -ItemType Directory -Force "$out\$folder" | Out-Null
}

function Find-Llvm([string]$Name) {
  if ($Llvm) { return Join-Path $Llvm "$Name.exe" }
  $found = Get-Command "$Name.exe" -ErrorAction SilentlyContinue
  if (-not $found) { throw "$Name not found: install LLVM or pass -Llvm <its bin folder>" }
  $found.Source
}

function Assert-Ran([string]$What) {
  if ($LASTEXITCODE -ne 0) { throw "$What failed (exit code $LASTEXITCODE)" }
}

# ---- build ----

$flags = "/nologo /W3 /Zi /D_CRT_SECURE_NO_WARNINGS /I`"$src`" /I`"$Jdk\include`" /I`"$Jdk\include\win32`" /Fo`"$out\obj\\`" /Fd`"$out\obj\\`""
$fakeServer = "cl $flags /LD `"$tests\agent\fake_server.c`" /Fe:`"$out\bin\fake_server.dll`""
# Incremental linking pads the sections clang's coverage data is in, which makes it unreadable.
$link = "/link /INCREMENTAL:NO"
# One command for all of it: setting up MSVC takes seconds.
if ($Coverage) {
  $measured = "`"$(Find-Llvm 'clang-cl')`" $flags /Od -fprofile-instr-generate -fcoverage-mapping"
  $Dll = "$out\bin\blunlock.dll"
  Invoke-Msvc ("$measured `"$tests\unit\test_blunlock.c`" /Fe:`"$out\bin\test_blunlock.exe`" $link" +
    " && $measured /LD `"$src\blunlock.c`" /Fe:`"$Dll`" $link && $fakeServer")
  Assert-Ran "Building"
} else {
  Invoke-Msvc "cl $flags /Od /fsanitize=address /MT `"$tests\unit\test_blunlock.c`" /Fe:`"$out\bin\test_blunlock.exe`" $link && $fakeServer"
  Assert-Ran "Building"
  if (-not $Dll) {
    $Dll = "$out\bin\blunlock.dll"
    & "$PSScriptRoot\build.ps1" -Jdk $Jdk -Out $Dll
  }
}
$Dll = (Resolve-Path $Dll).Path
& "$Jdk\bin\javac.exe" -encoding UTF-8 -d "$out\classes" (Get-ChildItem -Recurse "$tests\agent" -Filter *.java).FullName
Assert-Ran "Compiling the fake client"

# A crash writes no results, and misused JNI fails no test: either has to show in the report too.
function Write-Failure([string]$Suite, [string]$Test, [string]$What) {
  "<?xml version=`"1.0`" encoding=`"UTF-8`"?><testsuite name=`"$Suite`" tests=`"1`" failures=`"1`"><testcase classname=`"$Suite`" name=`"$Test`"><failure message=`"$What`"/></testcase></testsuite>" |
    Out-File -Encoding utf8 "$out\results\$Suite-failed.xml"
}

# ---- unit tests ----

Write-Host "`n== Unit tests"
$env:LLVM_PROFILE_FILE = "$out\coverage\unit-%p.profraw"
# Through Invoke-Msvc: the sanitizer's DLL is in MSVC's folder.
Invoke-Msvc "`"$out\bin\test_blunlock.exe`" `"$out\work\unit`" `"$out\results\unit.xml`""
if ($LASTEXITCODE -ne 0) {
  $failed += "unit"
  if (-not (Test-Path "$out\results\unit.xml")) { Write-Failure "unit" "the tests run to their end" "ended with exit code $LASTEXITCODE" }
}

# ---- the agent in a JVM ----

# Each scenario is one launch. "folder" is the Prometheus folder it runs in: the second launch gets the first one's, so
# it waits for it. The others don't depend on each other and run at the same time.
$rounds = @(
  @(
    @{ name = "without-agent"; folder = "none" },
    @{ name = "first-launch"; folder = "player" },
    @{ name = "server-down"; folder = "server-down" }
  ),
  @(
    @{ name = "second-launch"; folder = "player" },
    @{ name = "server-throws"; folder = "server-throws" },
    @{ name = "no-game-data"; folder = "no-game-data" },
    @{ name = "changed-client"; folder = "changed-client" }
  )
)

function Start-Scenario($Scenario) {
  $name = $Scenario.name
  $env:PROMETHEUS_FOLDER = "$out\work\$($Scenario.folder)"
  $env:JAVA_TOOL_OPTIONS = if ($name -eq "without-agent") { $null } else { "-agentpath:`"$Dll`"" }
  $classPath = if ($name -eq "no-game-data") { "$out\classes" } else { "$out\classes;$tests\agent\resources" }
  # Xcheck:jni reports misused JNI calls.
  $arguments = "-Xcheck:jni -Xmx256m -Dstdout.encoding=UTF-8 `"-XX:ErrorFile=$out\work\$name-hs_err.log`" `"-Djava.library.path=$out\bin`" " +
    "-cp `"$classPath`" AgentTest $name `"$out\work\$($Scenario.folder)\badlion`" `"$out\results\agent-$name.xml`""
  $process = Start-Process "$Jdk\bin\java.exe" $arguments -PassThru -NoNewWindow `
    -RedirectStandardOutput "$out\work\$name.out" -RedirectStandardError "$out\work\$name.err"
  $null = $process.Handle   # without it, Windows PowerShell loses the exit code
  @{ name = $name; process = $process }
}

$env:LLVM_PROFILE_FILE = "$out\coverage\agent-%p.profraw"
$before = @{ tool = $env:JAVA_TOOL_OPTIONS; folder = $env:PROMETHEUS_FOLDER }
try {
  foreach ($round in $rounds) {
    $launches = @($round | ForEach-Object { Start-Scenario $_ })
    foreach ($launch in $launches) {
      $name = $launch.name
      Write-Host "`n== Agent: $name"
      if ($launch.process.WaitForExit(120000)) {
        $launch.process.WaitForExit()
        $code = $launch.process.ExitCode
      } else {
        $launch.process.Kill()
        $launch.process.WaitForExit()
        $code = "none: stopped after 2 minutes"
      }
      $logs = "$out\work\$name.out", "$out\work\$name.err"
      Get-Content $logs -Encoding UTF8 | Write-Host
      $misuse = Select-String -Path $logs -Pattern "WARNING in native method|FATAL ERROR in native method" -Quiet
      if ($code -ne 0 -or $misuse) { $failed += $name }
      if ($misuse) { Write-Failure "agent.$name" "JNI is used correctly" "Xcheck:jni reported misuse, see the log" }
      elseif (-not (Test-Path "$out\results\agent-$name.xml")) { Write-Failure "agent.$name" "the JVM runs to its end" "exit code $code" }
    }
  }
} finally {
  $env:JAVA_TOOL_OPTIONS = $before.tool
  $env:PROMETHEUS_FOLDER = $before.folder
  $env:LLVM_PROFILE_FILE = $null
}

# ---- coverage ----

if ($Coverage) {
  Write-Host "`n== Coverage"
  $profdata = Find-Llvm "llvm-profdata"
  $cov = Find-Llvm "llvm-cov"
  foreach ($run in @{ name = "unit"; binary = "$out\bin\test_blunlock.exe" }, @{ name = "agent"; binary = $Dll }) {
    $name = $run.name
    $raw = @(Get-ChildItem "$out\coverage" -Filter "$name-*.profraw")
    if (-not $raw) { throw "The $name tests wrote no coverage data" }
    & $profdata merge -sparse -o "$out\coverage\$name.profdata" $raw.FullName
    Assert-Ran "Merging the $name coverage"
    # Out-File's UTF-16 or BOM would break the LCOV reader, so cmd redirects here too.
    cmd.exe /c "`"$cov`" export -format=lcov -instr-profile=`"$out\coverage\$name.profdata`" `"$($run.binary)`" `"$src\blunlock.c`" > `"$out\coverage\$name.info`""
    Assert-Ran "Exporting the $name coverage"
    & $cov report "-instr-profile=$out\coverage\$name.profdata" $run.binary "$src\blunlock.c"
  }
}

if ($failed) {
  Write-Host "`nFAILED: $($failed -join ', ')"
  exit 1
}
Write-Host "`nAll tests passed"
exit 0
