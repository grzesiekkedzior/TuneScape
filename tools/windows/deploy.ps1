# PowerShell 7; application-only staging, never an installer.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$QtRoot,
    [Parameter(Mandatory)][string]$CompilerBin,
    [Parameter(Mandatory)][string]$Executable,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$ReleaseMaterials,
    [switch]$OmitOptionalGraphicsFallbacks
)
$ErrorActionPreference='Stop'
$QtRoot=(Resolve-Path -LiteralPath $QtRoot).Path
$CompilerBin=(Resolve-Path -LiteralPath $CompilerBin).Path
$Executable=(Resolve-Path -LiteralPath $Executable).Path
$OutputDirectory=[IO.Path]::GetFullPath($OutputDirectory)
if((Test-Path -LiteralPath $OutputDirectory) -and (Get-ChildItem -LiteralPath $OutputDirectory -Force)) {
    throw 'Deployment requires an empty directory; existing files are preserved'
}
$repo=(Resolve-Path "$PSScriptRoot/../..").Path
if($ReleaseMaterials) {
    $ReleaseMaterials=(Resolve-Path -LiteralPath $ReleaseMaterials).Path
    foreach($name in 'CORRESPONDING-SOURCE.md','BUNDLED-COPYRIGHTS.md','APPROVED-DLLS.json') {
        $item=Get-Item -LiteralPath (Join-Path $ReleaseMaterials $name) -ErrorAction Stop
        if($item.PSIsContainer -or !$item.Length){throw "Missing reviewed release material: $name"}
    }
    $approved=Get-Content -Raw -LiteralPath (Join-Path $ReleaseMaterials 'APPROVED-DLLS.json') | ConvertFrom-Json -AsHashtable
    if($approved -isnot [System.Collections.IDictionary] -or !$approved.Count) {
        throw 'APPROVED-DLLS.json must map relative DLL paths (with /) to their reviewed SHA-256 hashes.'
    }
}
if ((& "$QtRoot/bin/qmake.exe" -query QT_VERSION) -ne '6.12.0') { throw 'Expected Qt 6.12.0' }
if ((& "$QtRoot/bin/qmake.exe" -query QMAKE_XSPEC) -ne 'win32-g++') { throw 'Expected a MinGW Qt SDK' }
$webpRelative = 'imageformats/qwebp.dll'
$webpSource = Join-Path "$QtRoot/plugins" $webpRelative
$compilerRuntime = @('libstdc++-6.dll','libgcc_s_seh-1.dll','libwinpthread-1.dll')
$prerequisites = @()
if ((& "$CompilerBin/g++.exe" -dumpfullversion) -ne '15.1.0' -or
    (& "$CompilerBin/g++.exe" -dumpmachine) -ne 'x86_64-w64-mingw32') {
    $prerequisites += 'Expected official MinGW GCC 15.1.0 x64.'
}
if (!(Test-Path -LiteralPath $webpSource -PathType Leaf)) {
    $prerequisites += "Missing $webpSource. Install Qt 6.12.0 > Qt Image Formats for MinGW 64-bit in Qt Maintenance Tool."
}
if ($prerequisites.Count) { throw ($prerequisites -join ' ') }
foreach ($runtime in $compilerRuntime) {
    if (!(Test-Path -LiteralPath (Join-Path $CompilerBin $runtime) -PathType Leaf)) {
        throw "Missing runtime in selected compiler: $runtime"
    }
}
if ((Get-Item -LiteralPath $webpSource).VersionInfo.FileVersion -ne '6.12.0.0') {
    throw "Wrong Qt version of source WebP plugin: $webpSource"
}

function Get-PeImports([string]$FilePath) {
    $pe = & "$CompilerBin/objdump.exe" -f -p $FilePath
    if ($LASTEXITCODE -ne 0 -or !($pe -match 'file format pei-x86-64')) {
        throw "Expected an x64 PE binary: $FilePath"
    }
    @($pe | ForEach-Object { if ($_ -match 'DLL Name:\s*(\S+\.dll)') { $Matches[1] } } | Sort-Object -Unique)
}

$webpImports = @(Get-PeImports $webpSource)
$appImports = @(Get-PeImports $Executable)
if ('Qt6Core.dll' -notin $webpImports -or 'Qt6Gui.dll' -notin $webpImports -or
    'Qt6Core.dll' -notin $appImports -or ($webpImports + $appImports) -match '^Qt6.+d\.dll$') {
    throw 'The Windows staging script requires Release Qt in both the app and WebP plugin.'
}
$entryEnvironment = @{}
foreach ($name in @('PATH','QT_PLUGIN_PATH','QT_QPA_PLATFORM_PLUGIN_PATH','QT_QPA_PLATFORM','QT_FORCE_STDERR_LOGGING')) {
    $entryEnvironment[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}
try {
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
# The marker remains on any failed or control-only staging.
$hold=Join-Path $OutputDirectory 'NOT-FOR-PUBLICATION.txt'
'Control staging only. Do not distribute without checked licensing and source materials.' |
    Set-Content -LiteralPath $hold -Encoding utf8
$env:PATH="$QtRoot/bin;$CompilerBin;$env:SystemRoot/System32;$env:SystemRoot"
Copy-Item -LiteralPath $Executable -Destination $OutputDirectory
$target=Join-Path $OutputDirectory ([IO.Path]::GetFileName($Executable))
$graphicsFlags=@()
if($OmitOptionalGraphicsFallbacks){$graphicsFlags=@('--no-opengl-sw','--no-system-d3d-compiler')}
& "$QtRoot/bin/windeployqt.exe" --release --no-compiler-runtime --no-translations --no-patchqt --include-plugins qwebp @graphicsFlags --dir $OutputDirectory $target
if($LASTEXITCODE){throw 'windeployqt failed'}
foreach ($runtime in $compilerRuntime) {
    # The SDK's bin directory may contain a runtime from an older compiler.
    Copy-Item -LiteralPath (Join-Path $CompilerBin $runtime) -Destination $OutputDirectory -Force
}
"[Paths]`nPrefix=.`nPlugins=." | Set-Content -LiteralPath (Join-Path $OutputDirectory 'qt.conf') -Encoding ascii
# Explicit fallback for FFmpeg runtime dependencies, always from the selected SDK.
Get-ChildItem -LiteralPath "$QtRoot/bin" -File | Where-Object Name -match '^(avcodec|avformat|avutil|swresample|swscale)-\d+\.dll$' | ForEach-Object {
    $path=Join-Path $OutputDirectory $_.Name
    if(!(Test-Path -LiteralPath $path)){Copy-Item -LiteralPath $_.FullName -Destination $path}
}
$webpDestination = Join-Path $OutputDirectory $webpRelative
if (!(Test-Path -LiteralPath $webpDestination -PathType Leaf)) {
    New-Item -ItemType Directory -Path (Split-Path $webpDestination) -Force | Out-Null
    Copy-Item -LiteralPath $webpSource -Destination $webpDestination
}
if ((Get-FileHash -LiteralPath $webpDestination).Hash -ne (Get-FileHash -LiteralPath $webpSource).Hash) {
    throw 'Staged WebP plugin does not match the selected Release Qt SDK.'
}
foreach ($dependency in $webpImports) {
    if ($dependency -match '^(api-ms-win-|ext-ms-win-)' -or
        (Test-Path -LiteralPath "$env:SystemRoot/System32/$dependency" -PathType Leaf) -or
        (Test-Path -LiteralPath (Join-Path $OutputDirectory $dependency) -PathType Leaf)) { continue }
    $candidate = Join-Path "$QtRoot/bin" $dependency
    if (!(Test-Path -LiteralPath $candidate -PathType Leaf)) { throw "Missing WebP dependency: $dependency" }
    Copy-Item -LiteralPath $candidate -Destination $OutputDirectory
}
Write-Host "WebP imports: $($webpImports -join ', ')"
$notices = New-Item -ItemType Directory -Path (Join-Path $OutputDirectory 'licenses') -Force
Copy-Item -LiteralPath "$repo/LICENSE" -Destination (Join-Path $notices.FullName 'GPL-3.0.txt')
Copy-Item -LiteralPath "$repo/THIRD_PARTY_NOTICES.md" -Destination $OutputDirectory
foreach($name in 'LGPL-2.1.txt','LGPL-3.0.txt','GCC-Runtime-Exception-3.1.txt','WebP.txt','libwebp-BSD-3-Clause.txt','FFmpeg.txt','Combinear-MIT.txt') {
    Copy-Item -LiteralPath "$PSScriptRoot/notices/$name" -Destination $notices.FullName
}
$sbom = New-Item -ItemType Directory -Path (Join-Path $notices.FullName 'vendor-sbom') -Force
foreach($module in 'qtbase','qtsvg','qtmultimedia','qtimageformats') {
    $candidate = "$QtRoot/sbom/$module-6.12.0.cdx.json"
    if(Test-Path -LiteralPath $candidate -PathType Leaf) {
        Copy-Item -LiteralPath $candidate -Destination $sbom.FullName
    } elseif($ReleaseMaterials) {
        throw "Missing installed SDK SBOM for $module. Confirm component provenance before releasing."
    } else {
        Write-Warning "Missing installed SDK SBOM for $module."
    }
}
if($ReleaseMaterials) {
    foreach($name in 'CORRESPONDING-SOURCE.md','BUNDLED-COPYRIGHTS.md','APPROVED-DLLS.json') {
        Copy-Item -LiteralPath (Join-Path $ReleaseMaterials $name) -Destination $notices.FullName
    }
}
foreach($required in @('Qt6Core.dll','Qt6Gui.dll','Qt6Widgets.dll','Qt6Network.dll','Qt6Multimedia.dll','Qt6Svg.dll',
                       'platforms/qwindows.dll','multimedia/ffmpegmediaplugin.dll',$webpRelative,
                       'avcodec-63.dll','avformat-63.dll','avutil-61.dll','swresample-7.dll','swscale-10.dll',
                       'libstdc++-6.dll','libgcc_s_seh-1.dll','libwinpthread-1.dll')) {
    if(!(Test-Path -LiteralPath (Join-Path $OutputDirectory $required))){throw "Missing deployment file: $required"}
}
$manifest=foreach($file in Get-ChildItem -LiteralPath $OutputDirectory -Recurse -File){
    $relative=[IO.Path]::GetRelativePath($OutputDirectory,$file.FullName)
    if($file.Name -match '^Qt6.*\.dll$' -and $file.VersionInfo.FileVersion -ne '6.12.0.0'){throw "Wrong Qt DLL: $relative"}
    if($file.Name -match '^(avcodec-60|avformat-60|avutil-58|swresample-4|swscale-7)\.dll$'){throw "Old FFmpeg: $relative"}
    if($file.FullName -eq $hold -and $ReleaseMaterials){continue}
    $hash=(Get-FileHash -LiteralPath $file.FullName).Hash
    if($file.Extension -eq '.dll'){
        $candidates=@((Join-Path "$QtRoot/bin" $file.Name),(Join-Path $CompilerBin $file.Name),(Join-Path "$QtRoot/plugins" $relative))
        $matching=@($candidates | Where-Object {(Test-Path -LiteralPath $_) -and (Get-FileHash -LiteralPath $_).Hash -eq $hash})
        if(!$matching.Count){throw "Unverified DLL provenance: $relative"}
        $id=$relative.Replace('\','/')
        if($ReleaseMaterials -and (!$approved.Contains($id) -or $approved[$id] -ne $hash)) {
            throw "DLL hash absent from the reviewed redistribution inventory or changed: $id"
        }
    }
    [pscustomobject]@{File=$relative;Bytes=$file.Length;Version=$file.VersionInfo.FileVersion;Sha256=$hash}
}
if($ReleaseMaterials -and @($manifest | Where-Object File -Like '*.dll').Count -ne $approved.Count) {
    throw 'Reviewed redistribution inventory contains extra DLL entries.'
}
$env:PATH="$env:SystemRoot/System32;$env:SystemRoot"
Remove-Item Env:QT_PLUGIN_PATH,Env:QT_QPA_PLATFORM_PLUGIN_PATH -ErrorAction SilentlyContinue
$env:QT_QPA_PLATFORM='windows'
$env:QT_FORCE_STDERR_LOGGING='1'
$probe = Start-Process -FilePath $target -ArgumentList '--verify-webp' -WorkingDirectory $OutputDirectory -WindowStyle Hidden -PassThru
try {
    if (!$probe.WaitForExit(20000)) { $probe.Kill(); throw 'Staged WebP verification did not exit.' }
    if ($probe.ExitCode -ne 0) { throw "Staged WebP decoding failed (exit $($probe.ExitCode))." }
} finally { $probe.Dispose() }
$manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $OutputDirectory 'deployment-manifest.json') -Encoding utf8
if($ReleaseMaterials){Remove-Item -LiteralPath $hold}
} finally {
    foreach ($name in $entryEnvironment.Keys) {
        [Environment]::SetEnvironmentVariable($name, $entryEnvironment[$name], 'Process')
    }
}
