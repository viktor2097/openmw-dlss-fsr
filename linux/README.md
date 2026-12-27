# OpenMW DLSS & FSR (Linux)

Native `LD_PRELOAD` port for Wayland and X11 without ReShade. Uses OpenGL-to-Vulkan interop (`GL_EXT_memory_object_fd` / `GL_EXT_semaphore_fd`), NVIDIA Vulkan NGX (DLSS-SR/DLAA + DLSS-G 2x to 6x + `VK_NV_low_latency2` Reflex), and AMD FidelityFX SDK v1.1.4 (FSR 3.1.4 SR + FSR 3.1 2x FG).

## Dependencies

Runtime: `vulkan-icd-loader` plus your GPU driver (`nvidia-utils`, `vulkan-radeon`, or `vulkan-intel`).

Build (Arch):
```bash
sudo pacman -S --needed base-devel cmake python glslang vulkan-headers vulkan-icd-loader
```

## Build

```bash
./build_linux.sh
```
Use `./build_linux.sh --clean` for a clean rebuild. Outputs `dist/libopenmw_dlss_fsr.so`, `dist/shaders/omw_dlss_fsr.omwfx`, and `dist/run_openmw_dlss_fsr.sh`.

## Install & run

1. Copy `dist/shaders/omw_dlss_fsr.omwfx` to your OpenMW shaders folder (e.g. `~/.local/share/openmw/data/shaders/`).
2. NVIDIA users: download `libnvidia-ngx-dlss.so.*` (DLSS SR) and optionally `libnvidia-ngx-dlssg.so.*` (DLSS-G / MFG on RTX 40/50) from [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS/tree/main/lib/Linux_x86_64/rel) and put them next to `dist/libopenmw_dlss_fsr.so`. Without them (or on AMD/Intel), FSR 3.1.4 SR + FG runs automatically.
3. Launch OpenMW:
   ```bash
   LD_PRELOAD=/path/to/dist/libopenmw_dlss_fsr.so openmw
   ```
   Or use `./dist/run_openmw_dlss_fsr.sh`, or in Steam/Lutris launch options set `LD_PRELOAD=/path/to/dist/libopenmw_dlss_fsr.so %command%`.
4. In OpenMW Launcher, enable Post-Processing and set Antialiasing to `0`. Press F2 in-game and enable `omw_dlss_fsr` (place it after visual post-FX shaders like Rafael's Shader Pack and before `true_hdr` if used).

## Env vars

| Variable | Effect |
|---|---|
| `OPENMW_DLSS_FSR_LOG=/path` | Override log path (default `~/.config/openmw/openmw_dlss_fsr.log`) |
| `OPENMW_DLSS_FSR_STDERR=1` | Print logs to stderr |
| `OPENMW_DLSS_FSR_DISABLE_HDR=1` | Force SDR swapchain |
| `OPENMW_DLSS_FSR_PRESENT_MODE=fifo\|mailbox\|immediate` | Override Vulkan present mode |
| `OPENMW_DLSS_FSR_FORCE_CPU_STAGING=1` | Use CPU staging instead of zero-copy FD interop |
| `SDL_VIDEODRIVER=wayland\|x11` | Force Wayland or X11 |
