# Windows Subsystem for Android

This repository contains the Windows-side WSA implementation for the Xiaomi Pad 8 Pro test branch, backed by Gunyah. It is separate from the Project Mu firmware repository.

The source tree is organized around the WSA runtime.

- `src/client` contains the WSA client, loading window and launch handoff.
- `src/window` contains the per-Android-application window.
- `src/host` contains the ARM64 Gunyah host and gfxstream bridge.
- `src/driver` contains the Gunyah RM, VirtIO block, display, GPU and vCPU driver sources.
- `src/native` contains the COM host and the native Windows presentation helper.
- `guest/android` contains the Android virtual-display JNI helper.
- `guest/boot` contains Android boot packets, DTB generation and profile builders.
- `packaging` contains the WSA package migration script. It can preserve the original SettingsApp when an original WSA package is supplied locally.
- `graphics/gfxstream/patches` contains the renderer changes used by the test branch.

## Build outputs

The GitHub Actions workflow builds a self-contained ARM64 `WsaGunyahHost.exe`, the .NET Framework WSA client and window binaries, the ARM64 native COM helper, the ARM64 display helper, and an unsigned ARM64 driver audit artifact. It does not upload Android virtual disks, Microsoft WSA packages, signing certificates or private keys.

The host supports both a prebuilt packet and a profile directory. The profile directory mode avoids a PowerShell launcher during normal startup.

```powershell
WsaGunyahHost.exe --profile-dir .\Profiles-Display --cores 2 --memory-mib 4096 `
    --display-dma --renderer .\Renderer\gfxstream_backend.dll --disk .\Android.raw
```

`WsaClient.exe` uses the compiled host when those files exist beside the runtime. The compatibility launcher under `tools/compat` remains available for older test directories and diagnostic options.

## Current boundary

This is a WSA backend and packaging source tree. The original Microsoft SettingsApp is not redistributed here. `Build-WSASettingsPackage.ps1` accepts a local original package and a locally built runtime, then preserves the original SettingsApp while replacing the client backend. A package must be signed with a certificate owned by the operator before Windows will install it.
The packaging command requires `-SigningThumbprint` explicitly, so a local test certificate is never selected by default.

The current Qualcomm Windows Vulkan ICD reports no supported external-memory handle for the guest allocation. The renderer therefore uses the tested shared ring and staged ColorBuffer path. The zero-copy status and probe output are kept under `docs/reference`.

## Safety

The repository never contains `Android.raw`, `*.img`, `*.pgv`, APKs, certificates or driver private keys. The build and test workflow does not load a driver, start a VM or modify a disk partition.
