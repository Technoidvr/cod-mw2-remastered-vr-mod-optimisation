# OptiLord VR Pack — Hub + MW2CR (`v0.9.0`) + MWR (`v0.2.0`)

**OptiLord** is an independently maintained community performance fork by **[TechnoidVR](https://github.com/Technoidvr)** combining unified VR launching/configuration (**OptiLord VR Hub**) with performance-focused VR editions for *Call of Duty: Modern Warfare 2 Campaign Remastered* (**`v0.9.0`**; lineage: `v0.1.0` → `v0.2.0` → `v0.3.0` → `v0.4.0` → `v0.5.0` → `v0.6.0` → `v0.7.0` → `v0.8.0` → `v0.8.1` → `v0.8.2` → `v0.9.0`) and *Call of Duty: Modern Warfare Remastered* (**`v0.2.0`**).

Huge thanks to:
- **[Aeka0](https://github.com/Aeka0)**, original creator of **[Overlord VR](https://github.com/Aeka0/Overlord)** (*MW2 Campaign Remastered* VR).
- **[lesan0622](https://github.com/lesan0622)**, creator of **[MWR-VR](https://github.com/lesan0622/MWR-VR)** (*Modern Warfare Remastered* VR).

> **SteamVR compatibility note:** To preserve existing SteamVR profiles, manifests, and controller bindings, the game client executable remains named **`overlord.exe`** (`application_key: "overlord"`, manifest `overlord.vrmanifest`, launcher/SteamVR display title `OptiLord (Overlord VR)`).

## All-in-One Downloads ([Releases](https://github.com/Technoidvr/cod-mw2-remastered-vr-mod-optimisation/releases))

All binaries for **OptiLord VR Hub**, **MW2CR**, and **MWR** are hosted together on the unified **[Releases](https://github.com/Technoidvr/cod-mw2-remastered-vr-mod-optimisation/releases)** page:

| Package | Game / Role | Highlights |
| --- | --- | --- |
| **`OptiLord-VR-Hub.exe`** *(Base — start here)* | Unified Launcher & VR Settings Configurator (**MW1R + MW2CR**) | Auto-detects MW1R & MW2CR installs, exposes FSR 1.0, DXVK, and AER (`90 Hz / 120 Hz`), and saves directly to `config.cfg`. |
| **`OptiLord-v0.9.0-Setup.exe`** / **`OptiLord-v0.9.0.zip`** | *CoD: MW2 Campaign Remastered* VR (`v0.9.0`) | Built on **Overlord Beta 8** — Native AMD FSR 1.0 (EASU + RCAS), DXVK Vulkan OpenXR (`h2-mod/dxvk` bundled), and Alternate Eye Rendering (AER). |
| **`OptiLord-MWR-v0.2.0-Setup.exe`** / **`OptiLord-MWR-v0.2.0.zip`** | *CoD: Modern Warfare Remastered* VR (`v0.2.0`) | Built on **MWR-VR** — Native AMD FSR 1.0 (EASU + RCAS), DXVK Vulkan OpenXR, and Alternate Eye Rendering (AER). ([MWR C++ source repo](https://github.com/Technoidvr/cod-mw1-remastered-vr-mod-optimisation)) |

## Highlights & Performance Architecture

OptiLord focuses on maximizing CPU/GPU frame pacing (especially on Ryzen processors and AMD/NVIDIA DX11/Vulkan drivers), cutting memory/TLS overhead, eliminating texture-streaming stutters, and improving VR gameplay reliability across **MW2CR (`Overlord Beta 8`)** and **MWR (`MWR-VR`)** (see [CHANGELOG.md](CHANGELOG.md), [OPTIMIZATIONS.md](OPTIMIZATIONS.md), and [OPTIMIZATIONS_FR.md](OPTIMIZATIONS_FR.md)):

- **AMD FidelityFX FSR 1.0, DXVK Vulkan OpenXR & AER (`v0.9.0` MW2CR / `v0.2.0` MWR)**: Native two-pass AMD FidelityFX **FSR 1.0** (**EASU** 12-tap spatial upscaler + **RCAS** 5-tap contrast-adaptive sharpening, `vr_fsr`) inside `texture_blit` working cleanly on both D3D11 and Vulkan; side-by-side **DXVK Vulkan renderer** (`vr_dxvk`, OpenXR only) with `XR_KHR_vulkan_enable` + `VkFormat <-> DXGI_FORMAT` swapchain interop reducing DX11 driver CPU overhead; experimental **Alternate Eye Rendering** (`vr_alternateEye`, OpenXR only, best at 90 Hz / 120 Hz) preserving per-eye temporal/TAA history and ATW poses; and the updated all-in-one **OptiLord VR Hub** (**Performance** section saving straight into `players2/h2-mod/config.cfg` for MW2CR and `overlord-mwr/profile/players2/config.cfg` for MWR).

- **Underbarrel Left-Hand Retention Fix (`v0.8.2`)**: Honored `vr_supportGripLock` (`true` by default) and `vr_weaponGripMode = toggle` across M203, GP-25, and Masterkey underbarrel grips (`underbarrel_runtime.cpp`, `weapon_carry_runtime.cpp`), suspended/rebased instead of dropping the support hand during brief tracking blips, >150 ms hitches, or pauses, and clamped empty M203 `shared_slider()` (`constraints.hpp`) when aiming close.
- **Riot Shield Defense & CheyTac M200 Bolt-Locking Fixes (`v0.8.1`)**: Fixed bullets hitting the oversized 30×30 native player collider (`g_entities[0]`) before a held VR Riot Shield (`native_shield.cpp`, `shield_trace.hpp`), kept shield defense active through brief optical HMD occlusion (using `controller_input::latest()` without requiring `aim.valid`), lowered shield bash threshold (`3.0` → `1.9 m/s`), and made CheyTac M200 / Intervention bolt locking fluid via single-step corner-turning, wider forward/lock detents, outward-drift compensation, and reliable slow release-frame locking (`rotating_bolt_gesture.hpp`, `manual_bolt.hpp`, `physical_reload_gesture.hpp`).
- **OpenXR Pose-Sync Fix, Late-Frame Pacing, CPU Hot-Path Relief & `1024px` Sun Shadow Reuse (`v0.8.0`)**: Staged `head_pose_bridge` handoff synced with `engine_stereo_bridge` (`stage_tracking_pose()` / `promote_staged_pose()`) so queued `N+1` predictions never overwrite active pair `N` and cause ATW head-tracking jitter on slight FPS dips; elapsed-time gate (`>= max(50 ms, 4 * predictedDisplayPeriod)`) preventing `SyncInterval = 0` from dropping valid world frames in ~2.4 ms; relaxed `sun_shadow_reuse` atlas validation for `1024px` shadows; conditional light-grid patching (`map_patches.cpp`), lock-free `prepare_frame()` & `head_pose_bridge::is_enabled()`, RTV0-scoped sun-shadow observation, O(1) `ladder_scene` lookup, phase-staggered `scheduler::loop()`, 500 ms locomotion hitch tolerance, and A/B `pairs.csv` + LOD diagnostic tools.

- **Generalized Sun Shadow Reuse, CommandList Caching, Triple-Buffered Ring & PIP Scope Modes (`v0.7.0`)**: Generalized `sun_shadow_reuse` across 512–4096px shadow maps, 1–4 active cascades, transparent sun shadows, and auxiliary scope views (`engine_stereo_sun_shadow.cpp`, `engine_stereo_owner_pass.cpp`) with per-reason diagnostic telemetry (`owner_status.cpp`); cached `ID3D11CommandList` objects in `hidden_area_mask.hpp` and `texture_blit.cpp`; scoped `K32QueryWorkingSetEx` arena checks via `validation_scope` (`engine_stereo_dynamic_arena.cpp`); added idle `draw_stub()` fast-path (`engine_stereo_draw_indexed.cpp`); expanded the stereo copy ring to triple buffering (`pair_count = 3`) while preventing completed-family re-issue (`take_view_family_for_frontend()`); and exposed `vr_scopeRenderMode` (`on`, `thermal_only`, `off`) in all 9 languages alongside stripping redundant Post-AA and SSR passes on glass PIP scope views.
- **Dual Shoulder Holsters, Trigger Zone Fixes & Multi-Zone Hover Haptics (`v0.6.0`)**: Independent left and right shoulder holsters (`left_back` + `right_back`, configurable via **Shoulder holster width** / `vr_holsterBackWidth` across all 9 launcher languages) to carry two two-handed / heavy weapons simultaneously, torso-yaw-aligned body pose for 180° room-scale turns and downward head tilt (`body_pose.hpp`), unblocked body holstering near walls, unified waist/underbarrel distance checks with `vr_supportGripLock` waist auto-unlock, tighter chest/NVG trigger arbitration (Foregrip `16`, NVG `18`, Chest/Abdomen `20`), `+4 cm` Quick Reload and `+0.35 m / +8°` world `use_lease` hysteresis, and distinct hover-readiness haptics across all body zones (`zone_hover_feedback`).
- **Clean 1-Click Installer & Uninstaller (`v0.5.0`)**: Self-extracting Windows Setup & Uninstaller (`OptiLord-v0.8.2-Setup.exe`) that auto-detects default MW2CR install folders (Battle.net config, Steam/Epic/common drive libraries, Windows Uninstall registry, and custom browse), automatically wipes obsolete/stale Overlord & OptiLord binaries (`overlord.exe`, `overlord.pdb`, `h2-mod/`, `steamvr/`, `vr_input/`, etc.) before installing to eliminate stale-binary bugs while preserving game files and campaign saves (`players2/`), and installs a lightweight `OptiLord-Uninstall.exe` (`HKCU` Windows Apps entry + Desktop shortcut toggle) for 1-click removal.
- **CPU Contention & Frame Pacing (`v0.4.0`)**: Telemetry-driven fixes from real Meta Quest 3 / RX 9070 / Ryzen 7 5700X captures: lock-free `requested_enabled()`, `applied_enabled()`, and `poll_capture()` in `runtime_backend.cpp`, `openxr_runtime.cpp`, and `openvr_runtime.cpp` (eliminates measured `1.0–4.5 ms` / max `87.5 ms` Frontend/Renderer stalls waiting on `xrWaitFrame` holding `mutex_`), one-time `THREAD_PRIORITY_ABOVE_NORMAL` pinning on the Present/Backend and Renderer/Frontend threads (`vr_component.cpp`), and a zero-observer fast-path in `engine_stereo_resource_ops.cpp` skipping `_ReturnAddress()` and 80-byte event construction across 500,000+ D3D11 copy/update calls when no observer is active.
- **GPU Render Scale, FidelityFX CAS & OpenXR Hidden Area Mesh (`v0.3.0`)**: Decoupled VR scene render resolution (`vr_renderScale`, 50%–120%) keeping the OpenXR swapchain and VR HUD sharp, 5-tap linear-space AMD FidelityFX CAS sharpening (`vr_sharpening`, 0%–100%) in `texture_blit`, and OpenXR `XR_KHR_visibility_mask` Hidden Area Mesh depth pre-stamping (`vr_hiddenAreaMesh`) in reverse-Z depth to skip invisible lens-corner pixels.
- **Dense-Scene CPU Hot-Path Optimizations (`v0.2.0` — *Operation Wolverines*)**: Removed per-target `d3d11::get_device_snapshot()` lock/COM churn and unused `get_current_binding()` + bypassed post-bootstrap probes via `bootstrap_complete()` (`engine_stereo_renderer.cpp`), avoided `OMGetRenderTargets` on ~95% of non-display targets (`engine_stereo_owner_pass.cpp`), added an 8-entry lock-free `non_matching_views` sun-shadow ring (`engine_stereo_sun_shadow.cpp`), armed HUD `copy_draw` conditionally to short-circuit 99.9% of 3D `DrawIndexed` calls (`native_hud_capture.cpp` / `engine_stereo_draw_indexed.cpp`), and streamlined `active_isolated_eye()` + `rewrite_admitted_view_synced()` (`engine_stereo_eye_resources.cpp`).
- **Dedicated Identity & Streaming Anti-Stutter (`v0.1.0`)**: Lock-free seqlock `watched_resources` filtering so background texture streaming no longer flushes `cache.foreign`, SEH `__try`/`__except` copy + `identity_count` replacing `ReadProcessMemory` syscalls in `texture_diagnostics.cpp`, cached Bnet file sizes + `std::mutex` synchronization in `database.cpp`, and 9-language launcher rebranding.
- **Included Phases 1–4 DX11 / OpenXR / Memory & VR Gameplay Fixes**: Direct `CopyResource` OpenXR eye blit, dirty-checked D3D11 isolation `Set*` calls, merged single-`CommandList` spatial panel rendering, lazy storage (`SizeOfImage` reduced from **282.9 MB to 111.7 MB**, TLS template reduced by **98.2%**), `DXGI_FORMAT_R11G11B10_FLOAT` swapchain priority, single-`Flush()` stereo submission, `1 ms` timer + `ABOVE_NORMAL_PRIORITY_CLASS`, room-scale doorway collision sync, assault-rifle shoulder/back holster + haptics, and widened belt ammo pouch / charging handle grab tolerances.

## Version History

| OptiLord Version | Upstream Base | Key Highlights |
| --- | --- | --- |
| **`v0.9.0`** *(current)* | Overlord Beta 8 *(+ MWR `v0.2.0` in unified pack)* | **AMD FSR 1.0, DXVK Vulkan OpenXR, AER & All-in-One Hub**: native two-pass EASU + RCAS `vr_fsr` in `texture_blit`, side-by-side DXVK (`vr_dxvk`, `h2-mod/dxvk/` bundled, OpenXR `VkFormat <-> DXGI_FORMAT` interop), experimental Alternate Eye Rendering (`vr_alternateEye`, 90/120 Hz recommended), and unified `OptiLord-VR-Hub.exe` with MW1R + MW2CR Performance settings. |
| **`v0.8.2`** *(current)* | Overlord Beta 8 | **Underbarrel Left-Hand Retention Fix**: honors `vr_supportGripLock` and `vr_weaponGripMode = toggle` across M203/GP-25/Masterkey grips, survives brief tracking blips/hitches/pauses (`suspend_grip()` + stroke rebase), and clamps empty M203 `shared_slider()` within `breakaway`. |
| **`v0.8.1`** | Overlord Beta 8 | **Riot Shield Defense & CheyTac M200 Bolt-Locking Fixes**: extends `BulletTrace` / `cone_damage` limit past the local player's 30×30 AABB with world-wall check, tolerates optical HMD occlusion (`grip` IMU valid without `aim.valid`), lowers shield bash threshold (`1.9 m/s` / `0.07 m`), and fixes CheyTac M200 bolt locking (corner turn from `travel <= 0.10`, outward drift scaling, wider closing detent `0.12`, release-frame lock completion). |
| **`v0.8.0`** | Overlord Beta 8 | **OpenXR Pose-Sync & Late-Frame Fixes, CPU Hot-Path Relief & `1024px` Sun Shadows**: staged `head_pose_bridge` handoff synced with `engine_stereo_bridge` eliminating head jitter on minor FPS dips, elapsed-time gate for `pending_presents >= 4` with `SyncInterval = 0`, `1024px` sun shadow reuse fix, conditional `map_patches` write, lock-free `prepare_frame()` / `is_enabled()` / cached dvars, O(1) `ladder_scene`, staggered `scheduler::loop()`, 500 ms locomotion hitch tolerance, and `pairs.csv` A/B capture diagnostics. |
| **`v0.7.0`** | Overlord Beta 8 | **Generalized Sun Shadow Reuse, CommandList Caching & PIP Scope Optimization**: multi-resolution/cascade/transparent/auxiliary `sun_shadow_reuse` with diagnostic counters, cached `ID3D11CommandList` in `hidden_area_mask` & `texture_blit`, scoped `K32QueryWorkingSetEx` arena checks, idle `draw_stub()` bypass, triple-buffered copy ring (`pair_count = 3`) + completed-family fix, and `vr_scopeRenderMode` (`on` / `thermal_only` / `off` across 9 languages) + Post-AA/SSR stripping on glass scopes. |
| **`v0.6.0`** | Overlord Beta 8 | **Dual Shoulder Holsters, Trigger Zone Fixes & Hover Haptics**: independent left/right shoulder holsters (`vr_holsterBackWidth` in all 9 languages) to carry two two-handed weapons, 180°/downward-tilt torso pose tracking, unblocked wall-adjacent holstering, waist/underbarrel/NVG/chest priority arbitration, Quick Reload & `use_lease` exit hysteresis, and distinct multi-zone hover readiness haptics. |
| **`v0.5.0`** | Overlord Beta 8 | **Clean 1-Click Installer & Uninstaller**: self-extracting `OptiLord-v0.5.0-Setup.exe` with MW2CR auto-detection (Battle.net, Steam/Epic/common libraries, Uninstall registry, custom browse), automatic stale-binary purge before upgrade (preserving game files and `players2/` saves), lightweight `OptiLord-Uninstall.exe`, `HKCU` Windows Apps entry, and Desktop shortcut toggle. |
| **`v0.4.0`** | Overlord Beta 8 | **CPU Contention & Frame Pacing**: lock-free `requested_enabled()`, `applied_enabled()`, and `poll_capture()` eliminating Frontend/Renderer stalls waiting behind `xrWaitFrame`, `THREAD_PRIORITY_ABOVE_NORMAL` pinning on Present/Backend & Renderer/Frontend threads, and zero-observer D3D11 copy/update fast-path. |
| **`v0.3.0`** | Overlord Beta 8 | **GPU Render Scale, FidelityFX CAS & Hidden Area Mesh**: decoupled `vr_renderScale` (50%–120%), linear-space AMD FidelityFX CAS `vr_sharpening` (0%–100%), OpenXR `XR_KHR_visibility_mask` (`vr_hiddenAreaMesh`) reverse-Z depth stamping, and English-first documentation/releases. |
| **`v0.2.0`** | Overlord Beta 8 | **Dense-Scene CPU Hot-Path Optimizations (*Operation Wolverines*)**: lock-free target selection & post-bootstrap probe bypass, ~95% fewer non-display `OMGetRenderTargets` calls, 8-entry lock-free sun-shadow negative ring, conditional HUD `copy_draw` short-circuiting 99.9% of 3D `DrawIndexed` calls, streamlined `active_isolated_eye()` + `rewrite_admitted_view_synced()`. |
| **`v0.1.0`** | Overlord Beta 8 | **OptiLord Identity & Streaming Anti-Stutter**: lock-free `watched_resources` seqlock, SEH copy in `texture_diagnostics.cpp`, cached file sizes + mutex in `database.cpp`, Phase 4 DX11/OpenXR/HUD optimizations, Phases 1–3 memory/CPU/OpenXR gains, and VR gameplay fixes. |

## Quick Install Guide

1. Make sure you have a complete, legally owned installation of *Call of Duty: Modern Warfare 2 Campaign Remastered* and/or *Call of Duty: Modern Warfare Remastered* (exit the game and close **MSI Afterburner** / RivaTuner).
2. Download the files you need from the unified **[Releases](https://github.com/Technoidvr/cod-mw2-remastered-vr-mod-optimisation/releases)** page:
   - **Step A — Download the base Hub (`OptiLord-VR-Hub.exe`)**: Put `OptiLord-VR-Hub.exe` anywhere convenient as your central launcher & VR settings configurator for both **MW1R** and **MW2CR**.
   - **Step B (Recommended) — 1-Click Installers**:
     - For **MW2CR**: run **`OptiLord-v0.9.0-Setup.exe`**, confirm or browse to your MW2CR root folder (beside `MW2CR.exe`), and install (`h2-mod/dxvk/` included).
     - For **MWR**: run **`OptiLord-MWR-v0.2.0-Setup.exe`**, confirm or browse to your MWR root folder, and install.
     - Both setups wipe obsolete binaries cleanly while preserving game data and campaign saves, and register `OptiLord-Uninstall.exe` in Windows Apps (`HKCU`) for 1-click removal.
   - **Step B (Alternative) — Manual Archives (`OptiLord-v0.9.0.zip` / `OptiLord-MWR-v0.2.0.zip`)**: Extract **all contents** directly into your game root folder keeping the directory structure (`overlord.exe`, `openxr_loader.dll`, `overlord.vrmanifest`, `h2-mod/`, `steamvr/`, `vr_input/`). If upgrading manually over an older build, remove obsolete `overlord.exe`, `overlord.pdb`, `h2-mod/`, `steamvr/`, and `vr_input/` files first. *Reminder: the executable remains named **`overlord.exe`** for SteamVR compatibility.*
3. Power on your VR headset and wake both controllers (**OpenXR** is recommended — e.g., Virtual Desktop/VDXR or Steam Link/SteamVR; **OpenVR** is available as a backup in VR Settings).
4. Configure VR Performance settings in **`OptiLord-VR-Hub.exe`** (or launch **`overlord.exe`** directly), disable risky game settings if needed (*Shader Preloading*, *SSAA*, shadow caches), and click **Play** / **Singleplayer**.

## Recommended Settings for Dense Missions (e.g., *Wolverines!*)

In **OptiLord VR Hub** (or the in-game launcher **VR Settings → Performance**):

| Setting (`Dvar`) | Recommended Value | Effect & Behavior |
| --- | --- | --- |
| **AMD FidelityFX FSR 1.0** (`vr_fsr`) | **Enabled** *(with `vr_renderScale` 75%–90%)* | Uses 12-tap **EASU** spatial upscaling + 5-tap **RCAS** sharpening inside `texture_blit` on both D3D11 and DXVK OpenXR. |
| **DXVK Vulkan Renderer** (`vr_dxvk`) | **Enabled** *(OpenXR only)* | Routes the game through side-by-side DXVK (`h2-mod/dxvk/`) with OpenXR Vulkan swapchain interop to cut DX11 driver CPU overhead and improve frame pacing. |
| **Alternate Eye Rendering** (`vr_alternateEye`) | **Optional / Experimental** *(90 Hz or 120 Hz recommended)* | Renders alternating left/right eyes per engine frame with per-eye temporal/TAA history and ATW poses to relieve heavy GPU/render bottlenecks. OpenXR only. |
| **Render scale** (`vr_renderScale`) | **`80%` – `90%`** | Scales internal 3D stereo scene resolution (`50%`–`120%`) for major GPU relief in heavy outdoor scenes while keeping the OpenXR swapchain and VR HUD sharp. Applies on restart or `vr_reinit`. |
| **FidelityFX CAS sharpening** (`vr_sharpening`) | **`35%` – `50%`** | Applies 5-tap linear HDR AMD FidelityFX Contrast Adaptive Sharpening (`0%`–`100%`) to restore crisp detail after upscaling. Applies live with no restart. |
| **Hidden area mesh** (`vr_hiddenAreaMesh`) | **Enabled** *(default)* | Pre-stamps the OpenXR headset lens visibility mask (`XR_KHR_visibility_mask`) into reverse-Z depth to skip shading invisible peripheral pixels. |
| **Scope PIP rendering** (`vr_scopeRenderMode`) | **`Thermal only`** *(or Full PIP)* | Choose `Thermal only` on CPU-limited systems to use lightweight same-eye lens zoom on standard scopes while keeping native thermal scopes full PIP. |

## How to Test & Diagnose (`v0.8.2`)

1. **Head-Tracking Smoothness Below Target FPS (OpenXR / VDXR, SSW Off)**
   - Launch `overlord.exe` at **90 Hz** or **72 Hz** with SSW disabled, move to a demanding spot where framerate dips slightly below refresh rate (~80–85 FPS at 90 Hz), and rotate your head: head tracking should remain smooth with no double-vision/ATW snap jitter.
2. **Console Frame & Sun-Shadow Telemetry (`vr_status` / `owner_status`)**
   - Open the in-game console (`~`) during gameplay and run `vr_status`:
     - Check `completed=... world=... menu_only=... empty=...`: `empty` must stay near `0` during FPS dips instead of climbing continuously.
     - With shadows set to `1024px`, check `sun_shadow_reuse:` (`vr_status` or `owner_status`): `eligible_left` and `skipped_right` should increment instead of `reject(.../tex/...)` rejecting 100% of frames.
3. **Stick Locomotion Hitch Tolerance (500 ms)**
   - Hold the movement thumbstick forward across brief streaming/shader micro-stutters (150–500 ms): walking should continue smoothly without requiring you to release the stick to neutral (pause, focus loss, recentering, and >500 ms stalls still safely require neutral).
4. **CPU & LOD Region Capture A/B Workflow (`vr_perfStart` / `vr_perfMark` / `vr_perfStop`)**
   - Enable *CPU performance capture* (or use console commands `vr_perfStart`, `vr_perfMark slow`, `vr_perfStop` around a heavy area), then compare captures to distinguish draw-call spikes (`draw_indexed` rising) from CPU/driver/shader stalls (`us_per_draw` rising):
     ```powershell
     python -I tools/analyze_region_capture.py <capture.bin> --output out_run
     python -I tools/compare_region_captures.py out_before out_after --marker slow
     ```
   - See [LOD_TEST_FR.md](LOD_TEST_FR.md) for the step-by-step console dvar diagnostic checklist (`r_drawSModels`, `r_spotLightShadows`, `sm_usedSunCascadeCount`, `fx_draw`, `r_umbra`).
5. **Automated Offline Verification Suites**
   - Build `--with-vr-tests` and run the offline VR probes/smoke binaries (`vr-runtime-mock-smoke.exe`, `vr-runtime-no-loader-smoke.exe`, `vr-aggregate-publication-tests.exe`, `vr-d3d11-draw-indexed-probe.exe`, `vr-d3d11-execution-probe.exe`, `vr-d3d11-output-merger-probe.exe`, `vr-d3d11-eye-resource-isolation-probe.exe`, `vr-d3d11-resource-ops-probe.exe`, `vr-sun-shadow-readback-tests.exe`, `vr-engine-stereo-probe-smoke.exe`, `vr-engine-view-probe-smoke.exe`, `vr-engine-scene-extent-tests.exe`, `vr-attachment-pose-tests.exe`), plus `python tests/vr/test_installer.py`.
6. **Riot Shield & CheyTac M200 Gameplay Verification (`v0.8.1`)**
   - **Riot Shield**: Hold a riot shield in front of your face/chest while taking enemy fire and check `vr_shield_status` in the console (`~`): `blocked` / `cone_blocks` should increment cleanly with `stale_poses` staying near `0`. Push forward to test shield bash (`1.9 m/s`).
   - **CheyTac M200 / Intervention**: Cycle the bolt with a natural push-and-lock motion and trigger release; `vr-physical-reload-tests.exe` and `vr-weapon-grip-tests.exe` verify offline bolt-lock and shield invariants (`0 failures`).

Documentation: **[CHANGELOG.md](CHANGELOG.md)** · **[OPTIMIZATIONS.md](OPTIMIZATIONS.md)** *(English)* · **[OPTIMIZATIONS_FR.md](OPTIMIZATIONS_FR.md)** *(Français)* · **[LOD_TEST_FR.md](LOD_TEST_FR.md)** *(LOD Diagnostic)*

---

# Overlord (Upstream README)

English | [简体中文](README.zh-CN.md)

![Overlord](assets/steamvr/cover.png)

Bilibili/Aeka0: https://space.bilibili.com/10077845

Reposting is welcome; please include a link to this GitHub Repo.

Overlord is a VR mod for *Call of Duty: Modern Warfare 2 Campaign Remastered*. It adds native stereoscopic rendering, 6DOF head and hand tracking, physical weapon handling, and VR interactions for equipment, environments, and story sequences to the original campaign. The adaptations build on the game's existing weapon, ammunition, animation, and mission logic, preserving the original story presentation wherever possible.

### **Overlord is maintained by one person and is still in Beta, with no stable release yet. The project is undergoing intensive development. Many features have only been tested on the author's own machine, substantial compatibility and adaptation work remains, and stability is expected to be poor.**

### **Please keep expectations low and treat the current version as a test rather than a mature product. Please also avoid comparing it with projects that have benefited from a long period of refinement. Crashes and missing visuals have already been reported on many machines, and these problems are still being investigated and fixed.**

### **If you want a version that you can install and start playing with relatively little trouble, please wait for the stable release. If you would like to help improve stability, you are welcome to download, test, and report problems through [Issues](https://github.com/Aeka0/Overlord/issues). Thank you for your interest and support.**

### **You may still encounter adaptation issues in some scenes or story scripts during play. Custom mods made for the non-VR client are not expected to work with Overlord. Large code changes and refactoring may still take place, so developing mods at this stage is not recommended. Version updates may also break game saves and progress.**

## Known issues:

- If you encounter a `Create2DTexture` error, try disabling Shader Preloading in the game's graphics settings.
- MSI Afterburner may prevent Overlord from starting. This issue is still under investigation; for now, exit MSI Afterburner before launching Overlord.

## Main Features

- Stereoscopic rendering and head tracking: look around the game world through your headset and play the campaign in stereo.
- Weapon handling with both hands: hold and aim weapons with your controllers, with support for an off-hand grip, body holsters, and picking up weapons from the world.
- Physical reloading and chambering: operate magazines, slides, charging handles, magazine tubes, cylinders, or feed mechanisms according to each weapon's design. Different weapons retain their own handling procedures.
- Equipment and world interactions: adaptations for throwables, melee equipment, night vision goggles, and selected mission props.
- Campaign and story adaptations: VR controls and view adjustments for vehicles, mounted weapons, climbing, and scripted camera sequences.
- VR interface and settings: the native game interface presented in VR, plus a desktop launcher with English and Chinese interfaces, a first-time setup guide, and control help.
- Comfort and assistance options: adjust turning, controller alignment, selected visual effects, and assistance features, and configure the desktop spectator view.
- Optional features: players can adjust recoil, quick reloading, aim assistance, enemy melee damage, and other options.

## Requirements

- 64-bit Windows 10 or 11.
- A legally owned and installed copy of *Call of Duty: Modern Warfare 2 Campaign Remastered*.
- SteamVR and VR hardware that provides head and hand tracking through SteamVR.

The client uses Direct3D 11 and defaults to OpenXR, with OpenVR retained as a manually selected backup. The validated combination is Meta Quest controllers with SteamVR/OpenXR; other devices and runtimes require separate acceptance. Choose it under the launcher's VR Settings > Basics > VR backend; it applies when entering the game without restarting the launcher. See [runtime and rendering contracts](docs/vr-runtime-rendering.md) for selection and limitations.

Controller poses default to Legacy. The Standard pipeline using OpenXR coordinates remains a manually selected trial and requires separate headset acceptance. Select the pipeline under VR Settings > Calibration > Controller pose pipeline, then restart the game to apply it. Each pipeline retains its own calibration. Existing custom calibration remains in the legacy bank; choose a preset or adjust the standard bank separately. The position and angle descriptions list the selected pipeline's console commands for live in-game calibration.

The repository includes default input bindings for Oculus Touch (Meta Quest), Valve Index, and Vive Controller. Meta Quest controllers are the primary validated devices; Index controllers have also been tested in OpenVR, as described below. Other combinations may require adjustments to runtime bindings and controller alignment settings.

Pirated or cracked copies of the game are not supported. Mod releases do not include the full original game assets or provide download links for the game.

## Installation and First Use

When Beta and stable releases are published, installation packages will be available on the [Releases page](https://github.com/Aeka0/Overlord/releases). Before a release is available, refer to the source build instructions below.

1. Make sure the original game installation is complete.
2. Extract the VR client package into the game's root directory and run `overlord.exe`.
3. Start SteamVR, make sure your headset and controllers are connected, then click "Singleplayer".

When using the OpenVR backup, the client registers Overlord with SteamVR after its first successful connection. The standard and Debug builds register separately, with their own launch entries.

Keep the client and its resources in a layout similar to this:

~~~text
Game directory/
├─ overlord.exe
├─ openxr_loader.dll
├─ overlord.vrmanifest
├─ steamvr/
├─ vr_input/
└─ h2-mod/
~~~

Building the client does not automatically compile ZoneTool assets into fastfiles. Before a release, the source of the base data, package contents, and complete installation procedure still need to be confirmed. Developers can refer to the release preparation documentation.

## Basic Controls

Button names vary by controller and runtime binding. The following uses the common names Grip and Trigger:

| Action | Basic method |
| --- | --- |
| Move | Use the left stick. |
| Turn | Use the right stick. Choose smooth turning or snap turning in settings. |
| Hold a weapon | Move your hand near the appropriate grip point and hold Grip. |
| Fire | Hold the weapon's firing grip and squeeze Trigger with that hand. |
| Handle ammunition and parts | Use Trigger with a free hand to interact with magazines, ammunition, slides, or charging handles. The action depends on the weapon's design. |
| Holster a weapon | Move the weapon to a compatible body holster and release Grip. |

Magazine removal, loading, and chambering differ between weapons. For example, some weapons use a button to release the magazine, while others require you to pull it out manually. Pump-action shotguns, revolvers, and break-action weapons also have their own loading procedures. If the chamber is empty, you may still need to operate the slide, charging handle, or corresponding feed mechanism. Follow the instructions for the specific weapon in the launcher's "Help" page.

### Valve Index controllers (OpenVR)

The default Knuckles binding uses the physical thumbsticks for movement and
turning. Click the left thumbstick to sprint and the right to jump; right-stick
vertical movement uses the configured stance controls. Tap left A to pause/back,
or hold it to recenter. Right A shows the weapon HUD, and B uses the corresponding
hand's secondary weapon action. Squeeze the grip to hold and relax to release.
Firing responds to trigger travel before the mechanical click; capacitive trigger
touch remains a separate input.

The merged Beta 4 build was tested in-game with Index controllers and a Pimax
Dream Air in OpenVR. This does not establish OpenXR or general device acceptance. An existing
custom SteamVR binding can override the shipped defaults; select the default
Knuckles binding to use these mappings.

## Settings and Usage Tips

For your first session, configure controller alignment and turning before adjusting other options to suit your preferences. The first-time setup guide saves valid selections immediately; changes on the full "VR Settings" page are applied with the Save button.

The launcher offers visual, interaction, assistance, and cheat options. Get familiar with the default controls first, then adjust these as needed. Debug options are intended for troubleshooting and are usually unnecessary during normal play.

Launcher language and game language are managed separately. Switching the launcher's English or Chinese interface does not download or switch the original game's language assets.

Install updates manually from this project's [Releases page](https://github.com/Aeka0/Overlord/releases). The current VR version does not have an automatic update service.

## Current Status and Limitations

The project is still in development and release preparation.

- All interactions have been checked only on the developer's own machine, so coverage across all systems cannot be claimed. Support may vary between weapons, attachments, mission props, and story scenes.
- Device compatibility and performance need to be verified with the actual headset, controllers, runtime environment, and game scene. Device-specific adaptation has so far focused on Meta Quest 3.

The project does not currently publish unverified minimum hardware specifications, make performance promises, or guarantee an issue-free campaign. Confirmed compatibility, known issues, and version changes will be listed in release notes.

## Building from Source

Clone the repository with Git and initialize its submodules. Downloading GitHub's source ZIP does not include the required submodule contents.

Install Visual Studio's Desktop development with C++ tools and the Windows SDK, then run the following in the appropriate Developer Command Prompt:

~~~bat
git clone --recurse-submodules https://github.com/Aeka0/Overlord.git Overlord
cd Overlord
generate.bat
msbuild build\overlord.sln /t:client /m:2 /p:Configuration=RelWithDebInfo /p:Platform=x64 /p:PreferredToolArchitecture=x64 /p:CL_MPCount=4
~~~

`generate.bat` generates a Visual Studio 2022 project. The default toolset is v143. For an existing Visual Studio 2019 v142 toolchain, generate with `tools\premake5.exe vs2019`, use its x64 MSBuild, and specify `/p:PlatformToolset=v142`.

| Purpose | Build configuration | Client file |
| --- | --- | --- |
| Normal play and performance checks | `RelWithDebInfo` | `overlord.exe` |
| Development and troubleshooting | `Debug` | `overlord-debug.exe` |

Build output is placed in `build/bin/x64/<Configuration>/`. Use the executable and resources produced by the same build; do not mix mismatched versions.

See the [development guide](docs/development.md) for build details, checks appropriate to each change, and resource deployment. Other technical topics are listed in the [documentation index](docs/README.md). These developer documents are currently written mainly in English.

## Reporting Issues and Contributing

Search [existing issues](https://github.com/Aeka0/Overlord/issues) before submitting a report. Reports in English or Chinese are welcome.

While the problem is visible, press **Ctrl+Shift+F8** with the game window selected,
or run **`vr_diagnose`** in Overlord's console. After about five seconds, Explorer
opens with a diagnostic ZIP selected. Attach that one file and briefly describe
what happened and the mission/checkpoint or interaction. You do not need to copy
console text or manually collect versions and settings. If the game has already
crashed, attach its generated crash ZIP from `minidumps`. See the
[diagnostic guide](docs/vr-diagnostics-workflow.md) for capture contents and limits.

Do not upload game files, access credentials, or unchecked full memory dumps to public issues. See the [security policy](SECURITY.md) for reporting issues that involve sensitive personal information.

Read the [contributing guide](CONTRIBUTING.md) before working on the project. Changes should reuse existing components where possible, preserve the responsibility boundaries of native game logic, and clearly distinguish source checks, automated tests, and validation on actual hardware.

## License and Acknowledgments

The project code is licensed under [GNU GPLv3](LICENSE). Third-party code, fonts, and other resources retain their respective licenses and copyright notices. See the [third-party notices](THIRD_PARTY_NOTICES.md) and [source provenance](docs/source-provenance.md).

The VR adaptation is independently maintained by [Aeka0](https://github.com/Aeka0). This fork is not affiliated with or endorsed by the upstream project or its authors and do not disturb them. Maintenance and support for the VR changes are handled by this project.

The underlying code builds on H2-Mod and its earlier upstream projects, [IW6x](https://git.alterware.dev/alterware/iw6-mod) and [S1x](https://git.alterware.dev/alterware/s1-mod).

Thanks also to the following projects and contributors:
[momo5502](https://github.com/momo5502),
[JariKCoding](https://github.com/JariKCoding/CoDLuaDecompiler),
[xensik](https://github.com/xensik/gsc-tool),
[ZoneTool](https://github.com/ZoneTool/zonetool),
[quaK](https://github.com/Joelrau), and the related work of Valve, Khronos, and REFramework.

This is an independent community mod, not an official game release. Game names and trademarks belong to their respective rights holders. The project is intended for academic research and must not be used for piracy or attacks that circumvent copy protection. Users are responsible for any misuse.
