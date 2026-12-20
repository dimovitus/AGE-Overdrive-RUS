# AGE-Overdrive (Revolution Under Siege Gold)

Native 32-bit C++ engine optimization mod + Direct3D 8 → Direct3D 9 wrapper (`d3d8.dll`) for **Revolution Under Siege Gold** (`RUS.exe`, AGEod Delphi/Omega engine).

Built on top of [crosire/d3d8to9](https://github.com/crosire/d3d8to9) with runtime memory patches that fix the hardcoded 25 FPS engine cap, forced software vertex processing, and per-frame hover hit-test overhead — without modifying `RUS.exe` on disk.

## Measured Results

Tested on Windows 11 (Ryzen 9 5900X, RTX 5060 Ti, 1920×1080):

| Metric | Before | After (AGE-Overdrive v1.0) |
| :--- | :--- | :--- |
| Average FPS | ~20–25 FPS (hardcoded cap) | **119.8 FPS** (`TargetFPS = 120`) |
| 1% Low FPS | ~18–24 FPS | **113.0 FPS** (`MaxFrame: 10.27 ms`) |
| Hover hit-test cache hit rate | 0% (every frame) | **~70–79%** |

## What It Does

1. **Unlocks the hardcoded 25 FPS cap in RAM**
   - Patches `NormalTargetFPS` (`VA 0x0092BDD0`, Int64 `25` → `TargetFPS`), `TRenderer.Create` initial FPS (`VA 0x005CAC5A`), `HostingTargetFPS` (`VA 0x0092BDDC`), and bypasses the DFM `MaxFPS = 100` ceiling in `TOmegaTimer.AppOnIdle` (`VA 0x004CA48A`).
   - Automatically scales 2-second frame-based blink/watchdog dividers (`50` frames @ 25 FPS → `2 * TargetFPS`) and edge-scroll step sizes (`ScrollAmount` / `ScrollIncrease`) so animations and camera speed feel identical at high FPS.
2. **Hardware Vertex Processing + D3D9 Translation**
   - Translates Direct3D 8 calls to Direct3D 9 (`d3d8to9`) with `D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE` (preserving Delphi x87 FPU precision) and patches both HAL `CreateDevice` paths in `TOmegaScreen` (`VA 0x004C56FD`, `VA 0x004C570B`).
   - Enables `D3DSWAPEFFECT_DISCARD` with triple buffering in windowed/borderless mode.
   - Adds a user-mode state cache (`SetRenderState`, `SetTextureStageState`, `SetTexture`) and upgrades dynamic vertex buffers to `D3DUSAGE_WRITEONLY` for stall-free `D3DLOCK_DISCARD`.
3. **Hover Hit-Test Memoization**
   - Hooks the per-frame hover call to `TRenderer.GetThingUIDAtPos` inside `TRenderer.Render` (`VA 0x005CAEE7`), avoiding repeated full `TThing` scans and string allocations when the cursor and camera are unchanged. Mouse clicks call the original function directly with zero added latency.
4. **Disables Default Vector Region Borders**
   - Sets the in-memory default for `RegionsBorders` (`VA 0x0092A910`) to `0` (configurable via `DisableRegionBorders`).
5. **Low-Latency System Tuning**
   - Requests 0.5 ms kernel timer resolution via `NtSetTimerResolution` (`timeBeginPeriod(1)` fallback).
   - Optionally pins process affinity to the first CCD (`AffinityMaskHex = 0x0555` by default).

## Installation

1. Download `d3d8.dll` and `RUS_EngineMod.ini` from the [Releases](../../releases) page.
2. Copy both files into your game root directory next to `RUS.exe`:
   `...\Revolution Under Siege Gold\`
3. Launch the game normally (via Steam or `RUS.exe`).
4. Check `RUS_EngineMod.log` in the game root to verify all patches applied and view live FPS / 1% Low telemetry.

To uninstall, simply delete `d3d8.dll` and `RUS_EngineMod.ini`.

## Configuration (`RUS_EngineMod.ini`)

- `TargetFPS` (`30`–`300`, default `120`): target frame rate cap.
- `DisableRegionBorders` (`1` / `0`): disables default CPU vector region border drawing.
- `AutoScaleScrollSpeed` (`1` / `0`): scales scroll step size proportionally to `TargetFPS`.
- `EnableHoverHitTestCache` (`1` / `0`): enables hover hit-test caching (`HoverThrottleMs`, `StationaryHoverRefreshMs`).
- `ForceHardwareVertexProcessing` (`1` / `0`), `ForceFlipDiscardWindowed` (`1` / `0`), `ForceVSync` (`0` / `1`), `EnableStateCache` (`1` / `0`), `EnableDynamicVBUpgrade` (`1` / `0`).
- `EnableHighResTimer` (`1` / `0`), `PinToFirstCCD` (`1` / `0`), `AffinityMaskHex` (default `0x0555` for 6 physical cores on CCD0 of a Ryzen 9 5900X; adjust for your CPU).

## Building from Source

Requires **Visual Studio 2022 Build Tools** (x86 / MSVC C++17) and Windows 10/11 SDK:

```bat
build.bat
```

This builds `d3d8.dll` statically linked (`/MT /O2 /GL /LTCG`) with no external runtime dependencies.

## Credits & License

- Built on [crosire/d3d8to9](https://github.com/crosire/d3d8to9) (BSD-2-Clause, see [LICENSE.md](LICENSE.md)).
- `AGE-Overdrive` mod code (`source/age_overdrive.hpp`, `source/age_overdrive.cpp`).
