# Changelog

## v1.0.0

### Highlights
* Pure native C++20 runtime across Lock Screen (`Pryslo.Payload.dll`), Desktop (`Pryslo.Desktop.exe`), Boot Service (`Pryslo.Service.exe`), CLI (`Pryslo.exe`), and on-demand Mica + WebView2 Studio (`Pryslo.UI.exe`).
* Instant Frame-0 JPEG extraction (`MF` + `WIC`) applied to both Windows Lock Screen and Desktop for zero-delay visual transitions on cold boot and unlock.
* Windows 11 24H2/26H2 *RaisedDesktop* (`Progman -> SHELLDLL_DefView`) + legacy `WorkerW` support with multi-monitor mapping.
* Native System Tray menu inside `Pryslo.Desktop.exe` with zero extra background processes.
* Per-surface FPS capping (`Native`, `60`, `30`, `24 FPS`), dimming overlay (`0%–80%`), scaling (`fill`/`fit`/`stretch`), playback speed, audio controls, GPU hardware decode toggle, and folder playlists (`fixed`/`sequential`/`shuffle`).
* Automatic power and occlusion pause rules (`Battery Saver`, `Battery FPS Cap`, `Fullscreen`, `Per-Monitor Maximized`, `Display Off`, `Session Lock`), plus `IDXGIDevice3::Trim()` working-set optimization.
* GitHub Actions CI workflow, multi-res `.ico`/manifests, `install.ps1`, and portable release ZIP packager.
