# Windows: Qt 6.12.0 / MinGW 15.1

qmake remains primary. The reference kit uses FFmpeg 9.0.1. Keep Qt 6.7.0 with GCC 11.2 in a separate kit/build directory for historical reproduction; it is not release-qualified here. Do not replace individual FFmpeg DLLs or mix compiler runtimes.

Install Qt 6.12.0 MinGW x64, Qt Multimedia, **Qt Image Formats** (`qt.qt6.6120.addons.qtimageformats.win64_mingw`) and MinGW 15.1. Qt SVG, Widgets, Network, Concurrent and Test are supplied by the desktop base package. Verify that Qt SVG is actually present. Check qmake and g++ versions; a Qt directory named mingw_64 contains Qt libraries and does not itself establish the presence of the compiler. A label such as “Desktop Qt 6.12.0 MinGW 64-bit” also does not establish which compiler Qt Creator uses.

Qt loads `plugins/imageformats/qwebp.dll` (Release) or `qwebpd.dll` (Debug) from the matching SDK. Do not copy the plugin from Qt Creator, Qt Design Studio or another Qt build. Developer builds can still run without the add-on and show the existing fallback artwork. Windows CI and release staging require a working WebP decoder. Avoid setting a machine-wide `QT_PLUGIN_PATH`.

For an existing verified official MinGW archive, verify the SHA-256 recorded in `TuneScapeTests/audio_diagnostics/stage5e-comparison.json`, extract into a new permanent tools directory, and check gcc, g++, mingw32-make and gdb. Never extract over another compiler. Qt Creator: register that gcc/g++, its GDB, and the Qt 6.12 qmake in a dedicated Desktop kit. Select that kit in the project; do not infer its compiler from its display name. No global PATH changes are needed.

Run PowerShell 7 from the repository root. Use a fresh build destination (an ignored `build/` directory or an external directory), without `#` in its name. `build.ps1` checks the exact Qt and both GCC drivers, pins qmake's MinGW spec, pins the CMake C++ compiler and Ninja, and restores the process PATH after the builds. The CMake project enables C++ only.

```powershell
$repo = (Get-Location).Path
$qt = 'C:/Qt/6.12.0/mingw_64'
$cc = 'C:/Qt/Tools/mingw1510_64/bin'
$build = Join-Path $env:TEMP ('TuneScape-' + [guid]::NewGuid().ToString('N'))
$cmake = (Get-Command cmake.exe).Source
$ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
$ninja = 'C:/Qt/Tools/Ninja/ninja.exe'
$env:PATH = "$cc;$qt/bin;$env:SystemRoot/System32;$env:SystemRoot"
$env:QT_QPA_PLATFORM = 'offscreen'
$env:TUNESCAPE_REQUIRE_WEBP = '1'
& "$repo/tools/windows/build.ps1" -QtRoot $qt -CompilerBin $cc -BuildDirectory $build -CMake $cmake -Ninja $ninja
# The local EC certificate fixture needs the toolchain's OpenSSL runtime for QSslServer.
$env:PATH = "$(Join-Path (Split-Path $cc) 'opt/bin');$env:PATH"
$p = Start-Process "$build/qmake/TuneScapeTests/release/TuneScapeTests.exe" -WorkingDirectory $build -WindowStyle Hidden -PassThru -ArgumentList '-o','tests.txt,txt'
$p.WaitForExit()
if ($p.ExitCode) { throw 'QtTest failed' }
& $ctest --test-dir "$build/cmake" --output-on-failure --no-tests=error
if ($LASTEXITCODE) { throw 'CTest failed' }
```

Ninja and CMake must be installed. An explicitly selected `-DiagnosticGcc13` build with GCC 13.1 is available for local diagnostics when GCC 15.1 is unavailable; it does not qualify for Windows distribution. If diagnosing a kit without Qt Image Formats, leave `TUNESCAPE_REQUIRE_WEBP` unset. Default tests use local HTTP and temporary data. For the local TLS server test, use the existing `libssl-3-x64.dll` and `libcrypto-3-x64.dll` from the official toolchain's `opt/bin` on the test process PATH only. Do not copy them to staging: the deployed application uses Schannel. Existing backend-dependent tests remain opt-in through `TUNESCAPE_TEST_MEDIA=1`; enable them on a machine with functioning audio. CI runs the default suite without an audio-device requirement. Public streams require separate explicit URLs and are not part of CI.

## Deployment

The following produces a **control** staging directory, not an installer or a publishable package. For control builds the script writes `NOT-FOR-PUBLICATION.txt`.

```powershell
& "$repo/tools/windows/deploy.ps1" -QtRoot $qt -CompilerBin $cc -Executable "$build/qmake/TuneScapeCore/release/TuneScapeCore.exe" -OutputDirectory "$build/dist"
& "$repo/tools/windows/smoke.ps1" -Distribution "$build/dist" -ResultsDirectory "$build/smoke"
```

The deploy script requires the version-matched Release `imageformats/qwebp.dll`, asks the selected windeployqt to include it, and checks its architecture, imports and SHA-256 provenance. If needed, the script copies the plugin from the same SDK. MinGW runtime DLLs come explicitly from the verified compiler, not from a potentially older set in the Qt SDK's bin directory. The staged app runs `--verify-webp` to decode an offline fixture with developer PATH and Qt plugin paths removed. The manifest is written only after the probe passes. The script uses qt.conf instead of patching Qt DLLs; FFmpeg libraries come only from the selected SDK.

CMake's Windows install path requests qwebp (Qt 6.10+) and refuses to install when the selected SDK lacks the appropriate Debug or Release plugin. It is not the Windows release-packaging path. Use the PowerShell script for verifiable provenance and bundled license materials.

For distribution, complete the [redistribution checklist](../../THIRD_PARTY_NOTICES.md#before-publishing-a-windows-build). In a separate reviewed input directory, prepare `CORRESPONDING-SOURCE.md` with versioned URLs and SHA-256 values for the exact published source archives; `BUNDLED-COPYRIGHTS.md` containing all applicable third-party notices and terms for this build; and `APPROVED-DLLS.json` mapping each exact deployed DLL's relative path (using `/`) to its reviewed SHA-256. Derive candidate paths and hashes from a matching control manifest; the manifest is evidence of contents, not approval of the licenses. For example, the JSON shape is `{"platforms/qwindows.dll":"<actual reviewed SHA-256>"}`, with entries for **all** DLLs.

Run the same deploy command with a **new output directory** and append `-ReleaseMaterials <reviewed-directory>`. The script copies the base notices and the four module SBOMs, requires the reviewed documents and checks the exact DLL set against the reviewed hashes; the publication-hold marker is removed only after the staging checks pass. The switch is not a legal review or a clean-machine test. Keep and publish the exact corresponding source separately. Do not ship tests, toolchains or debug tools.

If you cannot establish redistribution permission for the software OpenGL fallback and the bundled Direct3D compiler, use `-OmitOptionalGraphicsFallbacks` for both the matching control and final deployment manifests. It passes Qt's `--no-opengl-sw` and `--no-system-d3d-compiler` switches. Verify GUI, FFmpeg and media/TLS on a clean Windows system with that option before shipping; omitting the binaries is not the same as validating runtime compatibility.

The smoke script opens our main window, checks its title and loaded qwindows/Qt DLL paths with developer PATH entries removed, then requests normal close. It uses an isolated working directory. It is intended for a desktop session, not the default headless CI suite. Passing on a developer machine does not qualify a clean Windows/VM deployment. Also validate actual playback, recording, TLS and long sessions before release.

Linux remains a separate native build with its own compatible Qt/FFmpeg/compiler. See the [build notes](../../TuneScapeCore/BuildHelp.txt); do not use Windows DLLs or infer Linux success from Windows tests. CI retains the Ubuntu job independently.
