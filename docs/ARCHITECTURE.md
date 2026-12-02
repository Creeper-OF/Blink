# Blink v2 Architecture

Blink v2 is a ground-up native Windows 11 file manager built for **Everything-grade search speed**, **tiny binary footprint (< 5 MB total)**, **full everyday usability without over-defensive blocks**, and **modern GPU-accelerated aesthetics**.

## Module Map

- `Blink.Core`: 3-lane priority multi-core thread pool (`Realtime`, `BackgroundUi`, `HeavyIo`), Fluent theme/backdrop configuration model, and upcoming `BLK6` flat memory-mapped search index & SIMD query engine.
- `Blink.UI`: Pure Win32 + D3D11 + Direct2D 1.1 + DirectWrite + DirectComposition renderer with premultiplied alpha over Windows 11 DWM Mica / Mica Alt / Acrylic / Solid / custom-wallpaper backdrops and critically-damped 120Hz spring animations.
- `Blink.App`: Frameless Win11 main window, multi-tab titlebar, breadcrumb/autocomplete navigation, virtualized file views, preview/details panes, and theme customization studio.
- `Blink.FileOps` *(M3)*: Native copy/move/delete/recycle/undo-redo, archive browsing (ZIP/7z/RAR/TAR), batch renamer, clipboard & OLE drag-drop.
- `Blink.IndexService` *(M2)*: Ultra-lightweight NTFS MFT + USN resident service serving memory-mapped `BLK6` index views with non-service multi-threaded fallback.
- `Blink.AgentCtl` *(M2)*: Opt-in `blinkctl.exe` CLI + MCP read-only query bridge for local AI coding agents.
- `Blink.ShellHost` *(M3)*: Isolated helper for third-party Shell context menu extensions (receiving paths via pipe, never argv).
- `Blink.Remote` *(M4)*: SFTP (password, passphrase key, SSH agent, host-key prompt) and WebDAV (LAN HTTP opt-in, self-signed cert trust, safe redirects).

## Engineering Guardrails

1. **Zero third-party UI runtime** (no WinUI 3, no WebView2, no Electron).
2. **Real safety, zero paranoia**: keep destructive-action confirmation, cross-volume copy-before-delete, copy-into-self guard, SSH argument guard, and offline cloud hydration skip — never block OneDrive, symlinks/junctions, mapped network drives, mounted ISOs, UNC, `\\wsl$`, or dotfiles.
3. **Honest verification**: every benchmark and test verifies real runtime behavior, never source-code grep simulations.
