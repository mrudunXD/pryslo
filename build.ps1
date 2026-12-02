param(
    [switch]$SkipServiceIfRunning
)

$ErrorActionPreference = "Stop"

$Root = $PSScriptRoot
$GenDir = Join-Path $Root "src\generated"
$OutDir = Join-Path $Root "build\x64\Release"
$ObjDir = Join-Path $Root "build\obj"

New-Item -ItemType Directory -Force -Path $GenDir, $OutDir, $ObjDir | Out-Null

# Locate latest Visual Studio vcvars64.bat dynamically (VS 2022 / 2025+ / Build Tools / GitHub Runners)
$VcVars = $null
$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $VsWhere) {
    $vsInstall = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null | Select-Object -First 1
    if ($vsInstall) {
        $cand = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $cand) { $VcVars = $cand }
    }
}
if (-not $VcVars) {
    $VcVars = Get-ChildItem "C:\Program Files*\Microsoft Visual Studio" -Filter "vcvars64.bat" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
}
if (-not $VcVars -or -not (Test-Path $VcVars)) {
    throw "Could not find Visual Studio C++ x64 build tools (vcvars64.bat)."
}

# Locate latest Windows 10/11 SDK cppwinrt.exe and rc.exe
$SdkBinRoot = "C:\Program Files (x86)\Windows Kits\10\bin"
$LatestSdkBin = Get-ChildItem $SdkBinRoot -Directory -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match "^10\.0\.\d+\.\d+$" -and (Test-Path (Join-Path $_.FullName "x64\cppwinrt.exe")) } |
    Sort-Object Name -Descending |
    Select-Object -First 1
if (-not $LatestSdkBin) {
    throw "Windows 10/11 SDK (cppwinrt.exe) not found under $SdkBinRoot."
}
$CppWinRT = Join-Path $LatestSdkBin.FullName "x64\cppwinrt.exe"
$RcExe    = Join-Path $LatestSdkBin.FullName "x64\rc.exe"
$FxcExe   = Join-Path $LatestSdkBin.FullName "x64\fxc.exe"
if (-not (Test-Path $FxcExe)) {
    throw "Windows 10/11 SDK fxc.exe not found at $FxcExe."
}
$ShaderGenDir = Join-Path $GenDir "shaders"
New-Item -ItemType Directory -Force -Path $ShaderGenDir | Out-Null

# Generate C++/WinRT headers if missing
$WinMd = "C:\Windows\System32\WinMetadata"
if (-not (Test-Path (Join-Path $GenDir "winrt\Windows.UI.Xaml.Controls.h"))) {
    Write-Host "[1/6] Generating C++/WinRT projection headers from $WinMd..."
    & $CppWinRT -input $WinMd -output $GenDir
    if ($LASTEXITCODE -ne 0) { throw "cppwinrt failed with exit code $LASTEXITCODE" }
} else {
    Write-Host "[1/6] C++/WinRT headers already generated."
}

$BuildServiceBlock = @"
echo [4/6] Compiling Pryslo.Service.exe...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$Root\src\common" ^
    "$Root\src\Pryslo.Service\main.cpp" ^
    "$ObjDir\pryslo_svc.res" ^
    /link /OUT:"$OutDir\Pryslo.Service.exe" ^
    wtsapi32.lib userenv.lib advapi32.lib user32.lib
if errorlevel 1 exit /b 1
"@

if ($SkipServiceIfRunning) {
    $svc = Get-Service -Name "PrysloService" -ErrorAction SilentlyContinue
    if ($svc -and $svc.Status -eq "Running") {
        $BuildServiceBlock = "echo [4/6] Skipping Pryslo.Service.exe (PrysloService is running)."
    }
}

$CmdScript = @"
call "$VcVars" >nul

echo [Resources] Compiling Win32 icons, manifests, and per-binary version info...
"$RcExe" /nologo /I"$Root\src\common" /dPRYSLO_FILE_DESC="\"Pryslo Desktop Engine\"" /fo"$ObjDir\pryslo_desk.res" "$Root\src\common\pryslo.rc"
if errorlevel 1 exit /b 1
"$RcExe" /nologo /I"$Root\src\common" /dPRYSLO_FILE_DESC="\"Pryslo Lock Screen Service\"" /fo"$ObjDir\pryslo_svc.res" "$Root\src\common\pryslo.rc"
if errorlevel 1 exit /b 1
"$RcExe" /nologo /I"$Root\src\common" /dPRYSLO_FILE_DESC="\"Pryslo CLI\"" /fo"$ObjDir\pryslo_cli.res" "$Root\src\common\pryslo.rc"
if errorlevel 1 exit /b 1
"$RcExe" /nologo /I"$Root\src\common" /dPRYSLO_FILE_DESC="\"Pryslo Studio\"" /fo"$ObjDir\pryslo_ui.res" "$Root\src\common\pryslo.rc"
if errorlevel 1 exit /b 1

echo [Shaders] Compiling HLSL interactive wallpaper shaders via fxc.exe...
"$FxcExe" /nologo /O3 /T vs_4_0 /E main /Fh "$ShaderGenDir\scene_vs.h" /Vn g_vsScene "$Root\src\common\shaders\scene_vs.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_icon_rain.h" /Vn g_psIconRain "$Root\src\common\shaders\scene_icon_rain.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_black_hole.h" /Vn g_psBlackHole "$Root\src\common\shaders\scene_black_hole.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_aurora.h" /Vn g_psAurora "$Root\src\common\shaders\scene_aurora.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_liquid_silk.h" /Vn g_psLiquidSilk "$Root\src\common\shaders\scene_liquid_silk.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_koi_pond.h" /Vn g_psKoiPond "$Root\src\common\shaders\scene_koi_pond.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_neural_mesh.h" /Vn g_psNeuralMesh "$Root\src\common\shaders\scene_neural_mesh.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_ferrofluid.h" /Vn g_psFerrofluid "$Root\src\common\shaders\scene_ferrofluid.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_glass_synth.h" /Vn g_psGlassSynth "$Root\src\common\shaders\scene_glass_synth.hlsl"
if errorlevel 1 exit /b 1
"$FxcExe" /nologo /O3 /T ps_4_0 /E main /Fh "$ShaderGenDir\scene_desktop_inception.h" /Vn g_psDesktopInception "$Root\src\common\shaders\scene_desktop_inception.hlsl"
if errorlevel 1 exit /b 1

echo [2/6] Compiling Pryslo.Payload.dll...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$GenDir" /I"$Root\src\common" ^
    "$Root\src\Pryslo.Payload\dllmain.cpp" ^
    "$Root\src\Pryslo.Payload\VisualTreeWatcher.cpp" ^
    /link /DLL /DEF:"$Root\src\Pryslo.Payload\Pryslo.Payload.def" ^
    /OUT:"$OutDir\Pryslo.Payload.dll" ^
    windowsapp.lib ole32.lib oleaut32.lib user32.lib d3d11.lib dxgi.lib d2d1.lib dwrite.lib windowscodecs.lib shcore.lib shlwapi.lib
if errorlevel 1 exit /b 1

echo [3/6] Compiling Pryslo.Desktop.exe...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$GenDir" /I"$Root\src\common" ^
    "$Root\src\Pryslo.Desktop\main.cpp" ^
    "$Root\src\Pryslo.Desktop\DesktopEngine.cpp" ^
    "$ObjDir\pryslo_desk.res" ^
    /link /SUBSYSTEM:WINDOWS /OUT:"$OutDir\Pryslo.Desktop.exe" ^
    windowsapp.lib mfplat.lib mf.lib mfreadwrite.lib mfuuid.lib d3d11.lib dxgi.lib dcomp.lib d2d1.lib dwrite.lib dwmapi.lib windowscodecs.lib wtsapi32.lib shlwapi.lib winhttp.lib user32.lib shell32.lib ole32.lib oleaut32.lib advapi32.lib
if errorlevel 1 exit /b 1

$BuildServiceBlock

echo [5/6] Compiling Pryslo.exe (CLI)...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$GenDir" /I"$Root\src\common" ^
    "$Root\src\Pryslo.CLI\main.cpp" ^
    "$Root\src\common\PosterHelper.cpp" ^
    "$ObjDir\pryslo_cli.res" ^
    /link /OUT:"$OutDir\Pryslo.exe" ^
    windowsapp.lib ole32.lib d3d11.lib dxgi.lib mfplat.lib mfreadwrite.lib mfuuid.lib windowscodecs.lib shell32.lib advapi32.lib user32.lib
if errorlevel 1 exit /b 1

echo [6/6] Compiling Pryslo.UI.exe (Native Direct2D Studio)...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$GenDir" /I"$Root\src\common" ^
    "$Root\src\Pryslo.UI\main.cpp" ^
    "$Root\src\common\PosterHelper.cpp" ^
    "$ObjDir\pryslo_ui.res" ^
    /link /SUBSYSTEM:WINDOWS /OUT:"$OutDir\Pryslo.UI.exe" ^
    windowsapp.lib d3d11.lib dxgi.lib dcomp.lib d2d1.lib dwrite.lib dwmapi.lib gdi32.lib psapi.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib mfplat.lib mf.lib mfreadwrite.lib mfuuid.lib windowscodecs.lib advapi32.lib user32.lib
if errorlevel 1 exit /b 1
"@

$TempBat = Join-Path $env:TEMP "pryslo_build.bat"
Set-Content -Path $TempBat -Value $CmdScript -Encoding ASCII

cmd.exe /c "`"$TempBat`""
if ($LASTEXITCODE -ne 0) { throw "MSVC build failed with exit code $LASTEXITCODE" }

Write-Host "Build succeeded! Outputs in ${OutDir}:"
Get-ChildItem $OutDir | Where-Object { $_.Extension -in ".exe", ".dll" } | Format-Table Name, Length
