# Contributing to Pryslo

Thanks for contributing to **Pryslo**!

## Development Setup

1. Install **Visual Studio 2022+** (`Desktop development with C++`) and **Windows 10/11 SDK** (including `cppwinrt.exe` and `rc.exe`).
2. Clone the repository and run the unified build script:
   ```powershell
   .\build.ps1
   ```
   `build.ps1` automatically resolves Visual Studio and SDK paths via `vswhere.exe`, caches `Microsoft.Web.WebView2` into `.deps\webview2\`, generates C++/WinRT headers into `src\generated\`, compiles Win32 `.rc` manifests/icons/embedded UI, and builds all 5 x64 Release outputs.

## Repository Layout

* `src/common/` — Shared C++20 configuration, JSON serializer, MF/WIC Frame-0 poster extractor, ACL & process helpers, playlist picker, shared actions
* `src/Pryslo.Payload/` — XAML TAP DLL (`Pryslo.Payload.dll`) for `LockApp.exe`
* `src/Pryslo.Desktop/` — Native `IMFMediaEngine` + DirectComposition Desktop engine & System Tray host (`Pryslo.Desktop.exe`)
* `src/Pryslo.Service/` — `LocalSystem` Windows Service + interactive `--watch` mode (`Pryslo.Service.exe`)
* `src/Pryslo.CLI/` — Command-line utility (`Pryslo.exe`)
* `src/Pryslo.UI/` — On-demand Mica + WebView2 Control Studio (`Pryslo.UI.exe`) + embedded `ui.html`
* `assets/` — Multi-resolution application icon (`pryslo.ico`) and DPI/execution manifest
* `scripts/` — User setup (`install.ps1`) and portable release packager (`package-release.ps1`)

## Guidelines

* Keep core runtime binaries (`Desktop`, `Service`, `Payload`, `CLI`) free of heavy frameworks and statically linked (`/MT`).
* Never commit local `C:\ProgramData\Pryslo` artifacts, user paths, or generated headers (`src/generated/` is gitignored).
* Run `.\build.ps1` and verify `Pryslo.exe --status` before opening a pull request.
