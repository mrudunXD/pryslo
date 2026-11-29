param(
    [switch]$SkipServiceIfRunning
)

$ErrorActionPreference = "Stop"

$Root = $PSScriptRoot
$GenDir = Join-Path $Root "src\generated"
$OutDir = Join-Path $Root "build\x64\Release"
$ObjDir = Join-Path $Root "build\obj"
$DepsDir = Join-Path $Root ".deps\webview2"

New-Item -ItemType Directory -Force -Path $GenDir, $OutDir, $ObjDir, $DepsDir | Out-Null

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

# Ensure WebView2 native SDK package is cached
if (-not (Test-Path "$DepsDir\build\native\include\WebView2.h")) {
    Write-Host "[0/6] Downloading Microsoft.Web.WebView2 native SDK..."
    $nupkg = Join-Path $DepsDir "Microsoft.Web.WebView2.zip"
    Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2" -OutFile $nupkg -UseBasicParsing
    Expand-Archive -Path $nupkg -DestinationPath $DepsDir -Force
    Remove-Item $nupkg -Force
}
$Wv2Inc = Join-Path $DepsDir "build\native\include"
$Wv2Lib = Join-Path $DepsDir "build\native\x64\WebView2LoaderStatic.lib"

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
    "$ObjDir\pryslo.res" ^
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

echo [Resources] Compiling Win32 icons, manifests, and embedded UI...
"$RcExe" /nologo /I"$Root\src\common" /fo"$ObjDir\pryslo.res" "$Root\src\common\pryslo.rc"
if errorlevel 1 exit /b 1
"$RcExe" /nologo /I"$Root\src\common" /fo"$ObjDir\pryslo_ui.res" "$Root\src\Pryslo.UI\pryslo_ui.rc"
if errorlevel 1 exit /b 1

echo [2/6] Compiling Pryslo.Payload.dll...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$GenDir" /I"$Root\src\common" ^
    "$Root\src\Pryslo.Payload\dllmain.cpp" ^
    "$Root\src\Pryslo.Payload\VisualTreeWatcher.cpp" ^
    /link /DLL /DEF:"$Root\src\Pryslo.Payload\Pryslo.Payload.def" ^
    /OUT:"$OutDir\Pryslo.Payload.dll" ^
    windowsapp.lib ole32.lib oleaut32.lib user32.lib d3d11.lib dxgi.lib shcore.lib shlwapi.lib
if errorlevel 1 exit /b 1

echo [3/6] Compiling Pryslo.Desktop.exe...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$Root\src\common" ^
    "$Root\src\Pryslo.Desktop\main.cpp" ^
    "$Root\src\Pryslo.Desktop\DesktopEngine.cpp" ^
    "$ObjDir\pryslo.res" ^
    /link /SUBSYSTEM:WINDOWS /OUT:"$OutDir\Pryslo.Desktop.exe" ^
    mfplat.lib mf.lib mfuuid.lib d3d11.lib dxgi.lib dcomp.lib d2d1.lib dwrite.lib dwmapi.lib wtsapi32.lib shlwapi.lib user32.lib shell32.lib ole32.lib oleaut32.lib advapi32.lib
if errorlevel 1 exit /b 1

$BuildServiceBlock

echo [5/6] Compiling Pryslo.exe (CLI)...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$GenDir" /I"$Root\src\common" ^
    "$Root\src\Pryslo.CLI\main.cpp" ^
    "$Root\src\common\PosterHelper.cpp" ^
    "$ObjDir\pryslo.res" ^
    /link /OUT:"$OutDir\Pryslo.exe" ^
    windowsapp.lib ole32.lib mfplat.lib mfreadwrite.lib mfuuid.lib windowscodecs.lib shell32.lib advapi32.lib user32.lib
if errorlevel 1 exit /b 1

echo [6/6] Compiling Pryslo.UI.exe (Studio)...
cl.exe /nologo /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DUNICODE /D_UNICODE /Fo"$ObjDir\\" /I"$GenDir" /I"$Root\src\common" /I"$Wv2Inc" ^
    "$Root\src\Pryslo.UI\main.cpp" ^
    "$Root\src\common\PosterHelper.cpp" ^
    "$ObjDir\pryslo_ui.res" ^
    /link /SUBSYSTEM:WINDOWS /OUT:"$OutDir\Pryslo.UI.exe" ^
    "$Wv2Lib" windowsapp.lib dwmapi.lib gdi32.lib psapi.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib mfplat.lib mfreadwrite.lib mfuuid.lib windowscodecs.lib advapi32.lib user32.lib
if errorlevel 1 exit /b 1
"@

$TempBat = Join-Path $env:TEMP "pryslo_build.bat"
Set-Content -Path $TempBat -Value $CmdScript -Encoding ASCII

cmd.exe /c "`"$TempBat`""
if ($LASTEXITCODE -ne 0) { throw "MSVC build failed with exit code $LASTEXITCODE" }

Write-Host "Build succeeded! Outputs in ${OutDir}:"
Get-ChildItem $OutDir | Where-Object { $_.Extension -in ".exe", ".dll" } | Format-Table Name, Length
