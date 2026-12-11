# Compiles and runs the QrDecode self-test, and exits with its verdict.
#
#     powershell -ExecutionPolicy Bypass -File .\tests\run-selftest.ps1
#
# The test needs Zig only, exactly like the app build - no framework, no network,
# no reference images on disk. Its reference matrices are checked in as
# tests\qr_vectors.inc; see tests\generate-vectors.js for where they came from.

param(
    [string]$Zig,
    [switch]$Verbose
)

$ErrorActionPreference = 'Stop'
$RequiredZig = '0.13.0'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$OutDir = Join-Path $root 'build'
$OutExe = Join-Path $OutDir 'qr_selftest.exe'
$LogFile = Join-Path $OutDir 'qr_selftest.build.log'

function Find-Zig {
    $candidates = New-Object System.Collections.Generic.List[string]
    if ($Zig) {
        if ((Get-Item -LiteralPath $Zig -ErrorAction SilentlyContinue).PSIsContainer) {
            $candidates.Add((Join-Path $Zig 'zig.exe'))
        } else {
            $candidates.Add($Zig)
        }
    }
    if ($env:ZIG_HOME) {
        $candidates.Add((Join-Path $env:ZIG_HOME 'zig.exe'))
        $candidates.Add($env:ZIG_HOME)
    }
    $onPath = Get-Command zig -ErrorAction SilentlyContinue
    if ($onPath) { $candidates.Add($onPath.Source) }

    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath $c -PathType Leaf)) { return (Resolve-Path -LiteralPath $c).Path }
    }
    return $null
}

$zigExe = Find-Zig
if (-not $zigExe) {
    throw "Zig not found. Looked at -Zig, ZIG_HOME and PATH. " +
          "Download zig-windows-x86_64-$RequiredZig.zip from https://ziglang.org/download/ and extract it."
}

$zigVersion = (& $zigExe version).Trim()
if ($zigVersion -ne $RequiredZig) {
    throw "Zig $RequiredZig required but found $zigVersion ($zigExe)."
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# Zig reports warnings on stderr, and PowerShell turns redirected native stderr
# into an error record that would look like a failed build. The log file is what
# keeps a successful compile from being misread as a failure.
$compileArgs = @(
    'c++', '-target', 'x86_64-windows-gnu', '-std=c++17', '-O2', '-static',
    (Join-Path $root 'tests\qr_selftest.cpp'),
    (Join-Path $root 'QrDecode.cpp'),
    '-o', $OutExe
)
& $zigExe @compileArgs *> $LogFile
if ($LASTEXITCODE -ne 0) {
    Get-Content -LiteralPath $LogFile | Where-Object { $_ -match 'error' } | Write-Host
    throw "the self-test did not compile (full log: $LogFile)"
}
if ($Verbose) { Get-Content -LiteralPath $LogFile | Write-Host }

Write-Host "[  ok  ] built $OutExe" -ForegroundColor Green
& $OutExe
$code = $LASTEXITCODE

if ($code -eq 0) {
    Write-Host "[  ok  ] QrDecode self-test passed" -ForegroundColor Green
} else {
    Write-Host "[FAIL] QrDecode self-test failed ($code)" -ForegroundColor Red
}
exit $code
