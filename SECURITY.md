# Security Policy

## Design Principles

* **No `LogonUI.exe` Injection:** Pryslo strictly targets `LockApp.exe` (which renders behind Windows Lock Screen overlays) and Explorer's desktop shell (`Progman` / `WorkerW`). Credential entry surfaces (`LogonUI.exe` / Winlogon) are never touched.
* **Zero System Binary Modifications:** No files in `C:\Windows` are patched, replaced, or renamed.
* **Scoped AppContainer Permissions:** Only `C:\ProgramData\Pryslo` media/config assets and explicit user-selected playlist folders receive `ALL APPLICATION PACKAGES` (`S-1-15-2-1`) Read/Execute ACLs so `LockApp.exe` can read selected wallpapers without weakening system permissions.

## Reporting a Vulnerability

Please report security issues privately through GitHub Security Advisories instead of opening a public issue so they can be investigated and patched responsibly.
