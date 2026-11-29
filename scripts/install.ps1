param(
    [switch]$InstallService,
    [switch]$NoShortcuts
)

$ErrorActionPreference = "Stop"
$BinDir = $PSScriptRoot
if (-not (Test-Path (Join-Path $BinDir "Pryslo.UI.exe"))) {
    $RelBin = Join-Path $PSScriptRoot "..\build\x64\Release"
    if (Test-Path (Join-Path $RelBin "Pryslo.UI.exe")) {
        $BinDir = (Resolve-Path $RelBin).Path
    } else {
        throw "Could not find Pryslo binaries. Run build.ps1 first."
    }
}

$UiExe  = Join-Path $BinDir "Pryslo.UI.exe"
$CliExe = Join-Path $BinDir "Pryslo.exe"

if (-not $NoShortcuts) {
    $WshShell = New-Object -ComObject WScript.Shell
    $DesktopDir = [Environment]::GetFolderPath("Desktop")
    $ProgramsDir = [Environment]::GetFolderPath("Programs")

    foreach ($dir in @($DesktopDir, $ProgramsDir)) {
        $lnk = $WshShell.CreateShortcut((Join-Path $dir "Pryslo Studio.lnk"))
        $lnk.TargetPath = $UiExe
        $lnk.WorkingDirectory = $BinDir
        $lnk.Description = "Pryslo Studio - Hardware-Accelerated Live Wallpapers"
        $lnk.IconLocation = "$UiExe,0"
        $lnk.Save()
    }
    Write-Host "[Pryslo] Created Desktop & Start Menu shortcuts."
}

if ($InstallService) {
    & $CliExe --install-service
}

Write-Host "[Pryslo] Launching Pryslo Studio..."
Start-Process -FilePath $UiExe
