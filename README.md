# vktop

A lightweight, `nvtop`-like GPU monitor for **Vulkan** devices. Built for **Apple Silicon on Asahi Linux** but works on any system with a Vulkan driver.

## What it shows

- **Device info** — GPU name, type, driver, Vulkan API version
- **Memory usage** — Real-time VRAM usage/budget via `VK_EXT_memory_budget` with color-coded bar graphs
- **Power draw** — System power sensors from `hwmon` (total, AC input, heatpipe, etc.)
- **Thermals** — Temperature readings from `hwmon` sensors

```
 vktop - Vulkan GPU Monitor                    14:32:07
────────────────────────────────────────────────────────
 Device:  Apple M1 Max (G13C C0)
 Type:    Integrated GPU
 Driver:  Honeykrisp (Mesa 25.3.6)
 Vulkan:  1.4.313
────────────────────────────────────────────────────────
 Memory
 VRAM 0 │ ████████░░░░░░░░░░░░░░░░ │ 16.09 GiB / 62.63 GiB (25.7%)
────────────────────────────────────────────────────────
 Power
 Total System Power           │   5.42 W
 AC Input Power               │   7.12 W
────────────────────────────────────────────────────────
 Thermals
 NAND Flash Temperature       │  32.0 °C
 Battery Hotspot              │  30.7 °C
 WiFi/BT Module Temp          │  41.4 °C
────────────────────────────────────────────────────────

 Press Ctrl+C to exit │ Refresh: 1s
```

## Why not nvtop?

`nvtop` doesn't support Apple GPUs on Asahi Linux. `vktop` uses the **Vulkan API** directly (specifically `VK_EXT_memory_budget`) and Linux `hwmon` sysfs for power/thermal data, so it works anywhere Mesa's Vulkan driver runs — including Apple Silicon via the Honeykrisp driver.

## Requirements

- Vulkan SDK/loader (`libvulkan`)
- CMake 3.16+
- A C11 compiler (GCC/Clang)
- A Vulkan-capable GPU with drivers installed

On Fedora/Asahi:
```bash
sudo dnf install vulkan-loader-devel vulkan-headers cmake gcc
```

## Build & Install

```bash
cmake -B build
cmake --build build
sudo cmake --install build          # installs to /usr/local/bin
# or
cmake --install build --prefix ~/.local  # installs to ~/.local/bin
```

## Usage

```bash
vktop
```

Refreshes every 1 second. Press `Ctrl+C` to exit.

## Limitations

- **No GPU utilization %** — The Asahi `agx` DRM driver does not yet expose `drm-engine` fdinfo stats, so there is no way to read GPU core busy percentage. This may be added in the future as driver support improves.
- **No per-process GPU memory** — Same reason; `drm-memory` fdinfo is not available yet.
- **Power/thermal sensors** are system-wide (from `macsmc`), not GPU-specific.

## Tested on

- Apple M1 Max — Asahi Linux (Fedora 42 Remix), Mesa 25.3.6 Honeykrisp driver

Should work on any Linux system with Vulkan drivers (AMD, Intel, NVIDIA with Mesa/NVK).

## License

MIT
