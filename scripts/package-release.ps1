param(
    [string]$Version = "1.0.0"
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$BinDir = Join-Path $Root "build\x64\Release"
$DistDir = Join-Path $Root "dist"
$StageDir = Join-Path $DistDir "Pryslo-v$Version-win64"
$ZipPath = "$StageDir.zip"

$Required = @(
    "Pryslo.exe",
    "Pryslo.UI.exe",
    "Pryslo.Desktop.exe",
    "Pryslo.Service.exe",
    "Pryslo.Payload.dll"
)

foreach ($f in $Required) {
    if (-not (Test-Path (Join-Path $BinDir $f))) {
        throw "Missing compiled binary '$f' in $BinDir. Run .\build.ps1 first."
    }
}

if (Test-Path $StageDir) { Remove-Item $StageDir -Recurse -Force }
if (Test-Path $ZipPath) { Remove-Item $ZipPath -Force }
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

foreach ($f in $Required) {
    Copy-Item (Join-Path $BinDir $f) $StageDir -Force
}
Copy-Item (Join-Path $Root "README.md") $StageDir -Force
Copy-Item (Join-Path $Root "LICENSE") $StageDir -Force
Copy-Item (Join-Path $Root "scripts\install.ps1") $StageDir -Force

Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -CompressionLevel Optimal
Write-Host "Packaged release archive: $ZipPath ($((Get-Item $ZipPath).Length) bytes)"
