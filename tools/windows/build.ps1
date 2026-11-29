# PowerShell 7, fresh Windows builds with explicitly selected tools.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$QtRoot,
    [Parameter(Mandatory)][string]$CompilerBin,
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$CMake,
    [Parameter(Mandatory)][string]$Ninja,
    [switch]$DiagnosticGcc13
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$QtRoot = (Resolve-Path -LiteralPath $QtRoot).Path
$CompilerBin = (Resolve-Path -LiteralPath $CompilerBin).Path
$CMake = (Resolve-Path -LiteralPath $CMake).Path
$Ninja = (Resolve-Path -LiteralPath $Ninja).Path
$BuildDirectory = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildDirectory)
if ((Test-Path -LiteralPath $BuildDirectory) -and (Get-ChildItem -LiteralPath $BuildDirectory -Force)) {
    throw 'Choose a new or empty build directory; no existing files were changed.'
}

$qmake = Join-Path $QtRoot 'bin/qmake.exe'
$expected = if ($DiagnosticGcc13) { '13.1.0' } else { '15.1.0' }
foreach ($compiler in @('gcc.exe', 'g++.exe')) {
    $driver = Join-Path $CompilerBin $compiler
    if ((& $driver -dumpfullversion) -ne $expected -or (& $driver -dumpmachine) -ne 'x86_64-w64-mingw32') {
        throw "Expected GCC $expected x64: $driver"
    }
}
if ((& $qmake -query QT_VERSION) -ne '6.12.0' -or (& $qmake -query QMAKE_XSPEC) -ne 'win32-g++') {
    throw "Expected Qt 6.12.0 MinGW qmake: $qmake"
}
$savedPath = $env:PATH
try {
    $env:PATH = "$CompilerBin;$QtRoot/bin;$env:SystemRoot/System32;$env:SystemRoot"
    foreach ($program in @('gcc.exe', 'g++.exe', 'mingw32-make.exe')) {
        $resolved = (Get-Command $program -CommandType Application | Select-Object -First 1).Source
        if ((Resolve-Path -LiteralPath (Join-Path $CompilerBin $program)).Path -ne $resolved) {
            throw "Unexpected PATH resolution for ${program}: $resolved"
        }
    }
    if ($DiagnosticGcc13) { Write-Warning 'GCC 13.1 diagnostic build only; not a release kit.' }
    Write-Host "Qt: $QtRoot; compiler: $CompilerBin ($expected); PATH: $env:PATH"
    New-Item -ItemType Directory -Path $BuildDirectory -Force | Out-Null
    $qmakeDir = (New-Item -ItemType Directory -Path (Join-Path $BuildDirectory 'qmake')).FullName
    Push-Location -LiteralPath $qmakeDir
    try {
        & $qmake (Join-Path $repo 'TuneScape.pro') -spec win32-g++ 'CONFIG+=release'
        if ($LASTEXITCODE) { throw 'qmake failed' }
        & "$CompilerBin/mingw32-make.exe" -j4
        if ($LASTEXITCODE) { throw 'qmake build failed' }
    } finally { Pop-Location }
    $cmakeDir = Join-Path $BuildDirectory 'cmake'
    & $CMake -S $repo -B $cmakeDir -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$QtRoot" "-DCMAKE_CXX_COMPILER=$CompilerBin/g++.exe" "-DCMAKE_MAKE_PROGRAM=$Ninja"
    if ($LASTEXITCODE) { throw 'CMake configure failed' }
    & $CMake --build $cmakeDir --parallel 4
    if ($LASTEXITCODE) { throw 'CMake build failed' }
} finally { $env:PATH = $savedPath }
