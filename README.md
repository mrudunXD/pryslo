# Pryslo

**Ultra-light, hardware-accelerated live MP4 wallpapers for both the Windows 11 Lock Screen and Desktop.**

Pryslo runs pure native C++20 video pipelines across your **Windows 11 Lock Screen** (`LockApp.exe` behind the clock, weather, and media controls) and **Desktop** (behind desktop icons via Windows 11 24H2/26H2 *RaisedDesktop* `Progman -> SHELLDLL_DefView` or legacy `WorkerW` DirectComposition). Zero `.NET` or always-on Chromium background bloat, instant Frame-0 startup fallback posters, on-demand Mica Control Studio, and precision laptop power controls.

---

## Why Pryslo?

| Feature | **Pryslo** | Lively Wallpaper | Windhawk Lock Mod | Wallpaper Engine |
| :--- | :--- | :--- | :--- | :--- |
| **Genuine Windows Lock Screen** (`LockApp.exe`) | **Yes (Native XAML/DComp)** | No | Yes (Mod only) | No |
| **Windows 11 Desktop** (`24H2+ RaisedDesktop` + `WorkerW`) | **Yes (Native `IMFMediaEngine`)** | Yes | No | Yes |
| **Background RAM (Engine + Service)** | **~10 MB total WS** | 250–600 MB | Depends on host | 120–400 MB |
| **Zero-Delay Boot/Logon Frame-0 Poster Bridge** | **Built-in (MF + WIC)** | No | No | No |
| **Zero System Binary Edits (`LogonUI.exe` untouched)** | **Yes (`sfc /scannow` clean)** | Yes | Hooks via Windhawk | Yes |
| **UI Memory Footprint When Closed** | **0 MB (on-demand Studio)** | Tray/UI resident | Windhawk UI | Qt/CEF resident |
| **Per-Surface FPS Cap / Dimming / Battery Saver** | **Yes** | Desktop only | Limited | Desktop only |
| **License** | **MIT Open Source** | GPLv3 | MIT Mod | Proprietary Paid |

---

## Architecture

```mermaid
flowchart LR
    UI["Pryslo.UI.exe\n(On-Demand Mica + WebView2 Studio)"] --> CFG["C:\\ProgramData\\Pryslo\\config.json"]
    CLI["Pryslo.exe\n(CLI + MF/WIC Frame-0 Posters)"] --> CFG
    SVC["Pryslo.Service.exe\n(LocalSystem Auto-Start / User Watcher)"] -->|Cold Boot & Win+L| LOCK["LockApp.exe + Pryslo.Payload.dll\n(XAML TAP + MediaPlayer / SwapChainPanel)"]
    SVC -->|Logon & Unlock| DESK["Pryslo.Desktop.exe\n(D3D11 + IMFMediaEngine + DComp + Tray)"]
    CFG --> LOCK
    CFG --> DESK
```

1. **`Pryslo.Payload.dll`** — Statically linked (`/MT`), AppContainer-safe XAML Diagnostics TAP injected cleanly into `LockApp.exe`. Inserts a `MediaPlayerElement` (or DPI-compensated `SwapChainPanel` when Lock FPS cap is enabled) + dim overlay directly behind the clock/widgets. Trims working set automatically on `Suspending` and respects Battery Saver and screen visibility.
2. **`Pryslo.Desktop.exe`** — Native `IMFMediaEngine` + Direct3D 11 + DirectComposition renderer parented behind desktop icons (`Progman` RaisedDesktop / `WorkerW`) with a lightweight native System Tray icon (`Open Pryslo Studio`, `Pause/Resume`, `Next Playlist Track`, `Sync with Lock`), `IDXGIDevice3::Trim()`, per-monitor videos, and fullscreen / maximized window occlusion auto-pause.
3. **`Pryslo.Service.exe`** — Optional `LocalSystem` boot-start service (`PrysloService`) for cold-boot pre-login Lock Screen playback and automatic unlock launch, or user-mode `--watch` without admin privileges.
4. **`Pryslo.UI.exe`** — On-demand Windows 11 Mica + Edge WebView2 Control Studio with embedded single-file UI, live byte-range local video previews, Library discovery, per-display assignment, Power rules, and live diagnostic log viewer.
5. **`Pryslo.exe`** — Fast scriptable CLI and Media Foundation/WIC Frame-0 JPEG poster bridge (`LockScreen::SetImageFileAsync` + `SPI_SETDESKWALLPAPER`).

---

## Building from Source

### Prerequisites
* **Windows 10 / 11 (x64)**
* **Visual Studio 2022 or newer** with **Desktop development with C++** and **Windows 10/11 SDK** (`cppwinrt.exe`, `rc.exe`)
* **PowerShell 5.1 or 7+** and internet access on first build (to cache `Microsoft.Web.WebView2` static SDK into `.deps/webview2`)

### Build All Binaries

```powershell
git clone https://github.com/your-org/pryslo.git
cd pryslo
.\build.ps1
```

Outputs are generated in `build\x64\Release\`:
* `Pryslo.UI.exe`
* `Pryslo.exe`
* `Pryslo.Desktop.exe`
* `Pryslo.Service.exe`
* `Pryslo.Payload.dll`

To package a portable release ZIP (`dist\Pryslo-v1.0.0-win64.zip`):

```powershell
.\scripts\package-release.ps1
```

---

## Quick Start

### Option 1: Launch Studio UI (Recommended)

```powershell
.\scripts\install.ps1
```

Creates Desktop & Start Menu shortcuts and opens **Pryslo Studio**. You can install the boot-time `LocalSystem` service directly from the **System & Logs** tab (or pass `-InstallService` to `install.ps1`).

### Option 2: CLI Usage

```powershell
# Apply a video to both Lock Screen & Desktop (with instant Frame-0 poster bridges)
.\build\x64\Release\Pryslo.exe --apply-both "C:\Videos\wallpaper.mp4"

# Or set independent videos / folder playlists / per-monitor targets
.\build\x64\Release\Pryslo.exe --apply-lock "C:\Videos\lock_folder"
.\build\x64\Release\Pryslo.exe --apply-desktop "C:\Videos\ultrawide.mp4" --monitor DISPLAY2

# Live-tune FPS caps, dimming, speed, and power rules
.\build\x64\Release\Pryslo.exe --set desktop.fpsCap=30 desktop.dimOpacity=0.10 lock.dimOpacity=0.15 power.pauseOnBatterySaver=true

# Run user-mode watcher (no admin needed) OR install boot-time service (UAC)
.\build\x64\Release\Pryslo.exe --watch
.\build\x64\Release\Pryslo.exe --install-service

# Check live engine, monitor, and power state
.\build\x64\Release\Pryslo.exe --status
```

---

## Safety & Troubleshooting

* **Zero lockout risk:** Pryslo never injects into `LogonUI.exe`, never patches `Windows.UI.Logon.dll`, and never alters system binaries (`sfc /scannow` passes untouched). Even if `LockApp.exe` is suspended or terminated, your PIN/password prompt works normally.
* **Microsoft Edge WebView2 Runtime:** Included pre-installed on Windows 11. Required only while `Pryslo.UI.exe` is open; core wallpaper engines (`Pryslo.Desktop.exe`, `Pryslo.Service.exe`, `Pryslo.Payload.dll`) have zero dependency on WebView2.
* **Logs:** Diagnostic logs live in `C:\ProgramData\Pryslo\logs\` (`payload.log`, `desktop.log`, `service.log`) and are viewable inside Studio under **System & Logs**.

---

## License

MIT License — see [LICENSE](LICENSE).
