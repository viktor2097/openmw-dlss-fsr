# OpenMW DLSS & FSR

DLSS and FSR upscaling + frame generation for OpenMW 0.49 to 0.52+.
No ReShade required on either platform: Windows uses a minimal standalone `opengl32.dll` OpenGL-to-D3D12 bridge, and Linux uses a standalone `LD_PRELOAD` OpenGL-to-Vulkan library.

## What it supports

- NVIDIA DLSS 4.5 SR / DLAA (RTX 20/30/40/50), DLSS-G 2x (RTX 40/50), Multi Frame Gen / Dynamic MFG up to 6x (RTX 50), NVIDIA Reflex, and optional DLSS 5 Neural Rendering (Windows)
- AMD FSR 3.1 / FSR 4 (RDNA 4 on Windows, FSR 3.1.4 on Linux) and AMD FSR 3.1 2x frame generation (works on AMD, NVIDIA, and Intel)
- Real engine inputs: lower-res 3D rendering, Halton jitter, texture MIP bias, Reverse-Z depth, camera + per-object & CPU-skinned motion vectors, camera matrices, and separate UI rendering so HUD/menus are not smeared by frame gen
- Compatible with Rafael's Shader Pack, Enhanced PBR Lighting, and `true_hdr.omwfx`

## Windows install (Standalone — No ReShade)

1. If upgrading from an older ReShade build, remove ReShade's `opengl32.dll` and `openmw_dlss_fsr.addon64` from your OpenMW folder.
2. Put `opengl32.dll` and the `fidelityfx\` folder next to `openmw.exe`.
3. Put `shaders\omw_dlss_fsr.omwfx` in `Documents\My Games\OpenMW\data\shaders\`.
4. NVIDIA users: download the [NVIDIA Streamline SDK](https://github.com/NVIDIA-RTX/Streamline/releases) and copy these DLLs from `bin\x64\` into `<OpenMW>\streamline\`:
   `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `nvngx_dlss.dll`, `sl.dlss_g.dll`, `nvngx_dlssg.dll`, `sl.reflex.dll`, `sl.pcl.dll`
   (Not shipped here due to NVIDIA licensing. Skip this on AMD/Intel and FSR will be used automatically.)
5. In OpenMW Launcher, enable Post-Processing, turn Antialiasing off (`0`), and turn in-game VSync off (recommended on Windows, especially when using NVIDIA App / Adrenalin VSync or G-Sync/FreeSync).
6. Press F2 in-game and enable `omw_dlss_fsr`. Shader order is flexible — place it **after** visual post-FX packs (like Rafael's Shader Pack / PBR) and **before** `true_hdr` (if used).

**Using with `true_hdr.omwfx` (Real HDR):** Keep `true_hdr` last in the F2 list (after `omw_dlss_fsr`). Our standalone `opengl32.dll` handles `true_hdr.omwfx` directly (HDR10 PQ BT.2020 + UI separation) with no extra DLL needed.

**Optional ReShade shaders (e.g. Lilium HDR Analysis):** Install ReShade in **DirectX 10/11/12 (`dxgi.dll`)** mode instead of OpenGL — it hooks our D3D12 swapchain directly with native HDR10 PQ detection and zero OpenGL CPU overhead. *(A legacy OpenGL `.addon64` build is also kept in releases for users who specifically need OpenGL ReShade depth-buffer shaders; note that real per-object/skinned motion vectors require the Standalone `opengl32.dll` or Linux build.)*

## DLSS 5 Neural Rendering (Optional, Windows / NVIDIA RTX)

Optional support for NVIDIA DLSS 5 Neural Rendering (NGX Feature 18), fed with OpenMW's HUD-less color, Reverse-Z depth, and unjittered camera motion vectors, with highlight-preserving HDR encode/resolve when `true_hdr.omwfx` is active.

- **Off by default** with zero overhead and no DLL loads when disabled or when `nvngx_dlssnr.dll` is absent.
- Place your own `nvngx_dlssnr.dll` in `<OpenMW>\streamline\nvngx_dlssnr.dll` (or next to `openmw.exe`). Not shipped here due to NVIDIA licensing.
- Enable **Enable DLSS 5** under **DLSS 5 Neural Rendering** in the F2 menu (`Style`, `Model Preset`, `Passes 1-3`, `Intensity`, `Local Tone`, `Local Structure`, and `Character Mask` controls). Runs Pre-SR when DLSS/FSR SR is active, or at native resolution when Upscaler is Off.

## Linux install

See [linux/README.md](linux/README.md).

## Notes

- Does not support the `openmw-rtx` fork (RTX Remix uses its own rendering pipeline and built-in DLSS).
- OpenMW's built-in FPS counter only shows base (pre-FG) FPS. Use PresentMon, NVIDIA Overlay, MangoHud, or your monitor's refresh counter to see generated FPS.
- OpenMW's framerate limit (and RTSS on Windows) caps base FPS before FG (e.g. 60 cap gives 120 at 2x, 240 at 4x). On Windows, use NVIDIA App / Adrenalin VSync (not the game's VSync) to cap final FG output. On Linux, in-game VSync and MangoHud/Gamescope cap final FPS directly.

## Building

Windows Standalone (Visual Studio C++ Build Tools):
```powershell
powershell -ExecutionPolicy Bypass -File .\build_standalone.ps1
```
Outputs `dist_standalone\opengl32.dll` and `dist_standalone\shaders\omw_dlss_fsr.omwfx`. For Windows AMD FSR runtime DLLs (`amd_fidelityfx_*_dx12.dll`), grab them from the [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases) and put them in `<OpenMW>\fidelityfx\`.

Windows Legacy ReShade Add-on:
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

Linux:
```bash
cd linux
./build_linux.sh
```
Outputs `linux/dist/libopenmw_dlss_fsr.so` with AMD FSR 3.1.4 SR + FG compiled in.

## License

MIT ([LICENSE](LICENSE)).

Third-party code included:
- ReShade API headers (`third_party/reshade/`, legacy `.addon64` build only): BSD-3-Clause / MIT
- NVIDIA Streamline public headers (`third_party/streamline/include/`): MIT (no NVIDIA binaries are included)
- AMD FidelityFX SDK (`third_party/fidelityfx/`, `linux/third_party/fidelityfx-vk/`): MIT
