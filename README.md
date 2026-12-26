# OpenMW DLSS & FSR

DLSS and FSR upscaling + frame generation for OpenMW 0.49 to 0.52+.
Windows uses a ReShade 6+ OpenGL-to-D3D12 addon. Linux uses a standalone `LD_PRELOAD` OpenGL-to-Vulkan library (no ReShade needed).

## What it supports

- NVIDIA DLSS 4.5 SR / DLAA (RTX 20/30/40/50), DLSS-G 2x (RTX 40/50), Multi Frame Gen / Dynamic MFG up to 6x (RTX 50), and NVIDIA Reflex
- AMD FSR 3.1 / FSR 4 (RDNA 4 on Windows, FSR 3.1.4 on Linux) and AMD FSR 3.1 2x frame generation (works on AMD, NVIDIA, and Intel)
- Real engine inputs: lower-res 3D rendering, Halton jitter, texture MIP bias, Reverse-Z depth, motion vectors, camera matrices, dynamic-object reactive mask for FSR 3.1 SR, and separate UI rendering so HUD/menus are not smeared by frame gen
- Compatible with Rafael's Shader Pack, Enhanced PBR Lighting, and `true_hdr.omwfx`

## Windows install

1. Install ReShade 6+ ("Full Add-on Support") to `openmw.exe` and pick OpenGL.
2. Put `openmw_dlss_fsr.addon64` and the `fidelityfx\` folder next to `openmw.exe`.
3. Put `shaders\omw_dlss_fsr.omwfx` in `Documents\My Games\OpenMW\data\shaders\`.
4. NVIDIA users: download the [NVIDIA Streamline SDK](https://github.com/NVIDIA-RTX/Streamline/releases) and copy these DLLs from `bin\x64\` into `<OpenMW>\streamline\`:
   `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `nvngx_dlss.dll`, `sl.dlss_g.dll`, `nvngx_dlssg.dll`, `sl.reflex.dll`, `sl.pcl.dll`
   (Not shipped here due to NVIDIA licensing. Skip this on AMD/Intel and FSR will be used automatically.)
5. In OpenMW Launcher, enable Post-Processing and turn Antialiasing off (`0`).
6. Press F2 in-game and put `omw_dlss_fsr` first in your shader list.

If you also use `true_hdr.omwfx`: keep `true_hdr` last in the F2 list and remove `openmw_true_hdr.addon64` so the two addons don't conflict (`openmw_dlss_fsr.addon64` handles `true_hdr.omwfx` directly).

## Linux install

See [linux/README.md](linux/README.md).

## Notes

- Does not support the `openmw-rtx` fork (RTX Remix uses its own rendering pipeline and built-in DLSS).
- OpenMW's built-in FPS counter only shows base (pre-FG) FPS. Use PresentMon, NVIDIA Overlay, MangoHud, or your monitor's refresh counter to see generated FPS.
- OpenMW's framerate limit (and RTSS on Windows) caps base FPS before FG (e.g. 60 cap gives 120 at 2x, 240 at 4x). On Windows, use NVIDIA App / Adrenalin VSync (not the game's VSync) to cap final FG output. On Linux, in-game VSync and MangoHud/Gamescope cap final FPS directly.

## Building

Windows (Visual Studio C++ Build Tools):
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```
Outputs `dist\openmw_dlss_fsr.addon64` and `dist\shaders\omw_dlss_fsr.omwfx`. For Windows AMD FSR runtime DLLs (`amd_fidelityfx_*_dx12.dll`), grab them from the [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases) and put them in `<OpenMW>\fidelityfx\`.

Linux:
```bash
cd linux
./build_linux.sh
```
Outputs `linux/dist/libopenmw_dlss_fsr.so` with AMD FSR 3.1.4 SR + FG compiled in.

## License

MIT ([LICENSE](LICENSE)).

Third-party code included:
- ReShade API headers (`third_party/reshade/`): BSD-3-Clause / MIT
- NVIDIA Streamline public headers (`third_party/streamline/include/`): MIT (no NVIDIA binaries are included)
- AMD FidelityFX SDK (`third_party/fidelityfx/`, `linux/third_party/fidelityfx-vk/`): MIT
