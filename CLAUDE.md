# CLAUDE.md

Guidance for Claude Code (claude.ai/code) working on this repo.

## Project Overview

DisplayXR Demo — Gaussian Splatting. Real-time 3D Gaussian Splatting viewer for glasses-free 3D displays, built on the DisplayXR OpenXR runtime via Vulkan. Loads `.spz` and `.ply` files, renders with asymmetric per-eye Kooima projection.

This is a **standalone repo**. It evolves independently — there is no source-mirror from the runtime. Edit code here directly; cut your own release tags here. The `common/` and `openxr_includes/` directories were originally seeded from the runtime tree but are now maintained in this repo.

## Runtime dependency

Requires the **DisplayXR runtime v1.3.0 or newer**. v1.3.0 ships the Vulkan transparent-window bridge (PR #215) that this demo now relies on unconditionally — the HWND is created with `WS_EX_NOREDIRECTIONBITMAP` and the session with `transparentBackgroundEnabled = XR_TRUE`, so older runtimes will produce a broken/black window. (v1.1.0+ is still required for the `XR_DXR_display_info` v12 rendering-mode fields the demo also queries.)

Install via `DisplayXRSetup-*.exe` from the [`displayxr-runtime` releases page](https://github.com/DisplayXR/displayxr-runtime/releases). The dev-orchestrator (`scripts/setup-displayxr.{sh,bat}`) and the meta-installer bundle ([`displayxr-installer`](https://github.com/DisplayXR/displayxr-installer)) both pin a known-good runtime version via `versions.json` — those installs are the recommended path for users. The shell ([`displayxr-shell-releases`](https://github.com/DisplayXR/displayxr-shell-releases)) is **optional** for this demo — only needed for the spatial workspace shell, which this demo does not use.

**F11 fullscreen requires post-v1.3.2 runtime** (fixed in [displayxr-runtime#236](https://github.com/DisplayXR/displayxr-runtime/pull/236), merged 2026-05-17, shipping in v1.4.0+). On v1.3.2 and earlier, F11 fullscreens to the top-left corner then crashes inside the Vulkan ICD: the per-app VK native compositor's DComp transparent-window bridge had no resize path, so `comp_vk_native_target_resize` freed the aliased DComp views and then called `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` with a `VK_NULL_HANDLE` surface. The shell-launched path (out-of-process `d3d11_service` compositor) is unaffected — F11 always worked there because shell-mode bypasses the per-app VK compositor entirely.

Apps load the runtime via the registry-resolved manifest (no `XR_RUNTIME_JSON` env var needed). On the dev machine, the installed runtime DLL lives at `C:\Program Files\DisplayXR\Runtime\DisplayXRClient.dll`.

## Repo layout

```
.
├── macos/                 Platform-specific entry + window handling (Cocoa/Metal/MoltenVK)
├── windows/               Platform-specific entry + window handling (Win32)
│   ├── main.cpp           HWND creation, WindowProc message pump
│   ├── xr_session.cpp     OpenXR session create, GraphicsBindingVulkan, win32_window_binding
│   └── displayxr/         Bundled runtime DLL artifacts at build time
├── 3dgs_common/           Vulkan compute pipeline, PLY + SPZ loaders, render pass
├── common/                Shared helpers: Kooima math, input, HUD
├── openxr_includes/       Vendored OpenXR + DisplayXR extension headers
├── installer/             Windows installer (NSIS or similar)
└── scripts/               Build scripts per platform
```

## Build commands

### Windows (preferred dev path)
```bat
scripts\build_windows.bat
```
Outputs to `build\windows\Release\gaussian_splatting_handle_vk_win.exe` plus bundled DLLs.

### macOS
```bash
brew install cmake ninja vulkan-sdk openxr-loader
./scripts/build_macos.sh
```
Outputs to `build/macos/gaussian_splatting_handle_vk_macos`.

### Linux (build-green only — issue #60, M8 Linux epic)
```bash
sudo apt-get install -y build-essential cmake ninja-build pkg-config \
  libvulkan-dev vulkan-validationlayers glslang-tools zlib1g-dev \
  libx11-dev libxcb1-dev libx11-xcb-dev libxxf86vm-dev libxcb-glx0-dev
./scripts/build_linux.sh
```
Outputs to `build/linux/gaussian_splatting_handle_vk_linux` plus
`build/run_gaussiansplat_linux.sh`. Uses system Vulkan (no MoltenVK) and a
from-source OpenXR loader pinned to `1.1.43` (equal to `.github/workflows/build-linux.yml`).
The Linux leg (`linux/main.cpp`) is a **hosted-NULL harness**: it passes no
window binding, so the runtime self-creates a window. Faithful app-owned
windowing/input and on-screen validation (needs the Linux runtime + a GPU + an
X server) is a later pass — see the `TODO(Phase 3)` in `linux/main.cpp` for
wiring `XR_DXR_xlib_window_binding` (runtime Phase 3a). The Linux leg uses the
**graphics** splat renderer (`GsAdrenoRenderer`): `GS_RENDERER` defaults to
`GRAPHICS` in `linux/CMakeLists.txt` and `scripts/build_linux.sh`, a compile-time
pin (see the table below). Recipe:
the runtime repo's `docs/guides/linux-demo-port.md`.

### Linux packaging (`.deb`) — one package for 22.04, 24.04 and 26.04
```bash
./scripts/package_deb_linux.sh                       # dist/displayxr-gaussiansplat_<ver>_amd64.deb
DXR_DEB_MAX_GLIBC=2.35 ./scripts/package_deb_linux.sh  # what CI enforces
```
A binary's glibc floor is its **build host's**, so the released `.deb` is built
in an `ubuntu:22.04` container (CI's `Deb` job) — the oldest supported release.
Three guards keep the one package installable and runnable on all three
(runtime issue #1656):

* `dpkg-shlibdeps` derives **versioned** `Depends`, so apt refuses a too-new
  package instead of installing one that then dies at exec;
* `STABLE_SONAMES` in `scripts/package_deb_linux.sh` fails the build on a newly
  linked system library whose package name is not identical on 22.04, 24.04 and
  26.04 (the t64 renames, `libcurl4` → `libcurl4t64`, are the trap);
* `DXR_DEB_MAX_GLIBC` fails a glibc floor above the oldest release.

`scripts/verify_deb_install_linux.sh` is the install-verifier CI's `DebInstall`
matrix runs in a pristine `ubuntu:<release>` container; `DebRelease` only
attaches the asset once all three pass. Never build a release `.deb` on a newer
host.

## Splat renderer selection (Windows: run time, from the GPU)

Two renderers live in `3dgs_common`: `GsRenderer` (compute compositor, for
immediate-mode GPUs) and `GsAdrenoRenderer` (graphics pipeline, for tile-based
GPUs). `gs_renderer_select.h` names the one a leg uses as `GsActiveRenderer`:

| Leg | `GS_RENDERER` default | `GsActiveRenderer` |
|---|---|---|
| Windows | `AUTO` | `GsAutoRenderer` (`gs_auto_renderer.h`, rules in `gs_renderer_choice.h`): **graphics on every GPU** (desktop vendors too, since the desktop measurement), compute only when the device lacks a format feature the graphics renderer needs (`gsGraphicsRendererMissing`) or when graphics `init()` fails (logged fallback). `DXR_GS_RENDERER=compute\|graphics` overrides; a `graphics` override is refused, with a log line, on a device missing such a feature. |
| macOS | `AUTO` | `GsAdrenoRenderer` (compile time) |
| Linux | `GRAPHICS` | `GsAdrenoRenderer` (compile time) |
| Android | n/a | `GsAdrenoRenderer`, included directly |

`-DGS_RENDERER=COMPUTE|GRAPHICS` is a hard compile-time pin on every desktop leg
and ignores `DXR_GS_RENDERER`. **Never key the Windows choice on `_M_ARM64`
again:** the shipped exe is x64 (the x64 runtime loads in-process, so a native
ARM64 exe is not an option) and runs emulated on Windows-on-ARM, where the GPU
is an Adreno. With the compute renderer there the dispatches hold the GPU, the
runtime's 60 Hz re-weave queues behind them, and head tracking plus the
transparent-window silhouette lag the content. The app log carries one
`Splat renderer: ... (...)` line per session; check it before reading any
performance number.

Through `GsAutoRenderer`, `renderEye`'s `transparentBg` decides the output alpha
on both renderers (the wrapper turns on `setHonorTransparentBg` for the graphics
one). What still differs behind the wrapper: `fitBoundsLegacy()` (percentile box
on graphics, equal to `fitBounds()` on compute), `loadDebugScene` (compute
only), `readSilhouetteCoverage` (on graphics it waits for every in-flight frame),
and the Windows swapchain is not created `MUTABLE_FORMAT`, so the graphics
renderer takes the blit + scratch + copy transfer there, not the present pass.
Memory: the graphics renderer keeps per-frame buffers per (frame in flight x
view), about 580 B per gaussian against the compute renderer's ~470 B plus a
fragment-sized sort that grows with the view, so expect a few hundred MB more
at 2 M gaussians, plus four full-size render targets (frames in flight x views) where compute has one.

**Render quality** (`gs_render_quality.{h,cpp}`, key `R`, README § Render
quality): Full / Balanced / Performance pick each view's render scale from its
size (`gsRenderQualityScale`). Both renderers resolve it per `renderEye`
(`resolveRenderScale`), so it is live and follows resizes; `DXR_GS_SCALE` wins
when set; Full keeps the historical path exactly. Remembered in
`<settings dir>/viewer.txt`; `DXR_GS_QUALITY` overrides one launch;
`DXR_GS_QUALITY_CYCLE_S=N` steps the levels on a timer and logs the fps of each
(unattended A/B). Android adds **Auto**, its default
(`gs_adaptive_scale.h`, a wrapper over displayxr-common's `dxr::AutoRenderScale`, whose
header has the rules; its default mode, which lowers and raises exactly as v1.34.0 did:
leave the experimental `Config::judgeLowering` off; `android/src/main/cpp/render_quality_setting.h`): the
measured frame interval drives `GsAdrenoRenderer::setRenderScaleOverride`, which sits
between `DXR_GS_SCALE` and the level, and, when the floor scale is not enough,
`setMaxRadiusFracOverride` (a splat size cap; Android's Performance has it too; an explicit
`DXR_GS_MAX_RADIUS_FRAC` wins); the row is in the chrome's More sheet
(`ViewerState::quality`, empty on desktop = no row), the choice and Auto's last state that held in
`<files dir>/viewer.txt`, `debug.dxr.gs.quality` overrides it. Call `g_quality.hold()`
whenever something other than the splats decides the frame rate. Unit tests: `gs_render_quality_test`,
`gs_adaptive_scale_test`, `gs_renderer_choice_test` (run in CI's Linux job).

**One depth sort per frame** (`gs_sort_share.{h,cpp}`, `DXR_GS_SORT_ONCE` /
`debug.dxr.gs.sortonce`; on for Android, off elsewhere): in `GsAdrenoRenderer` the
frame's first view does keygen + radix and parallel views draw with its order;
`gsCanShareSort` falls back to a sort per view. Preprocess and its culls stay per view, so
the keys of a frame that may be shared come from depth alone, culled splats included
(`KEY_ORDER_CULLED`): keyed last, a splat that only the first eye culls would be drawn
over everything in the other. Unit test: `gs_sort_share_test` (CI's Linux job).

## Input handling

Keyboard shortcuts are dispatched per leg: `windows/main.cpp::WindowProc` (`WM_KEYDOWN`), `macos/main.mm` (`MetalView keyDown:`), `linux/main.cpp::HandleWindowEvent`. The Library and the viewer chrome take input first (see below). A new shortcut also gets a row in the chrome's shortcuts sheet (`HelpRows` in `3dgs_common/browser/browser_hud.cpp`). The README documents the full list (WASD, M, F, Ctrl+Shift+3, Space, Tab, Esc, etc.).

## Library and viewer chrome (`3dgs_common/browser/`)

Every leg draws its controls with the shared UI kit (`displayxr::ui`) and opens scenes
from the in-app Library (`displayxr::browser`), both on ONE window-space HUD layer at
the screen plane, submitted last. Ported from the Model Viewer's `model_common/browser/`;
`3dgs_common/browser/README.md` is the map. Rules: no AppKit / D2D / SDL overlay views
for controls (a leg fills `gsbrowser::ViewerState` and handles `ViewerPress`); a new
setting gets a ViewerState field + a chip in `UpdateChip`, never a hand-made toast; see-
through draws nothing; the display-rig fit frames the safe rect (`common/splat_safe_area.h`),
the camera rig never does. Samples: `sample_splats.h` + `thumbs/<stem>_2x1.png` (1024x512
view pair) under `android/src/main/assets/thumbs/`, installed beside the binary on every
platform. A user scene's picture is made on its first open (`3dgs_common/gs_thumbnail.h`:
one offscreen view pair of the opening rig; the render thread only records and submits it,
the writer thread reads it back and encodes it) and stored as
`<ThumbnailKey(path or URI, size, mtime)>_2x1.png` (`browser/library_cache.h`, the ONE key
function the writer and the Library share; namespace `dxr::library`, the same files byte
for byte as the Model Viewer's); cache limit
500, oldest out. Off: `DXR_GS_THUMBS=0`, and by default in capture / probe runs. Android
places: `SceneLibrary.kt` keeps the folders (document trees, persisted read) + Recent in
SharedPreferences and the copies in `<cache>/library/<key>/<sanitized name>`; the native
catalog (`android/src/main/cpp/browser/android_places.h`) asks it for a tab-separated
listing on the provider thread each time the Library opens. The limits, the safe file
name, the copy-eviction plan and the key come from `library_cache.h` through JNI, so
both sides share one implementation. A scene that fails to load leaves Recent
(`gsbrowser::forget_recent`; Android: `MainActivity.libraryLoadFailed`); a pick that
cannot be read before any load (gone, permission lost, copy failed) brings the page back
with a short message (`gsbrowser::show_notice` + `request_show`; Android:
`nativeOpenFailed`); a Recent entry opened from its kept copy moves to the top
(`SceneLibrary.toTop`). The touch Library's places sheet (title + chevron)
can be seen on macOS with `DXR_GS_BROWSER_TOUCH=1` and `DXR_GS_VIEW_PROBE` `tap@FX/FY`. displayxr-common is pinned to a COMMIT while its UI kit PR (#106) is open; move
the pin to the tag it ships in.

## Loading a scene (`3dgs_common/gs_load_queue.h`, `gs_scene_prepare.h`)

Every load on every leg goes through `GsLoadQueue` (same names and shape as the Model
Viewer's `ModelLoadQueue`): a worker reads, parses and prepares the scene
(`<Renderer>::prepareScene`, static, CPU only: decode, cull, decimation, fit, pick set,
bounds; Android's APK sample copy is its `Stage`), and the render thread uploads the
vertices in pieces (`Pump`, 48 MB a call, outside `beginFrame`/`endFrame`) and swaps the
scene in (`beginAdopt` / `adoptStep` / `commitAdopt`). What depends on "loaded" (framing,
viewpoints, Recent, the thumbnail's arming, the title, the capture chip) runs in the
load's `done`, on the render thread, after the swap. A newer `Load` drops an older one
(the PLY, SOG and SPZ readers stop early through `GsLoadCancelled()`). The old scene stays
loaded until the swap unless `GsKeepOldSceneWhileLoading` says the two do not fit
(Android/unified: 40% of the device heap, desktop: 75%, and 512 MB of system memory left
after the upload); then it is freed first. Either way it is not drawn from `Load` on
(`setSceneHidden` on the renderers: the backdrop alone) and the HUD shows a wait
animation in the middle of the canvas (`gs_load_wait.h`, pure; each leg calls
`UpdateWait` once a frame). A load that fails or is cancelled shows the old scene again.
Where no HUD is drawn (see-through) the old scene stays on screen; `LoadNow` hides
nothing; the Library's picture is drawn under a `GsShowSceneScope`. The MCP `load_splat` tool and capture /
probe runs (`DXR_GS_CAPTURE_FRAME`, `DXR_GS_VIEW_PROBE`, ...) load at once with `LoadNow`
so frame-counted scripts still see the scene; `DXR_GS_BACKGROUND_LOAD=1` loads in the
background anyway (macOS, a test aid for interaction during a load). `loadScene()` stays
as the synchronous form of the same two halves. Quit does not wait for a parse:
`Shutdown(200)` detaches a worker that cannot stop yet and the desktop legs end with
`GsQuitWithoutWaiting`.

A scene that lands through `Pump` assembles from a swarm of dots in 2.6 s of wall-clock
time, from the focus outward (`gs_reveal.h` + `shaders/reveal.glsl`, the web SDK's
"assemble" with its defaults; the header has a C++ mirror of the shader, change the two
together). Each leg calls `GsLoadQueue::UpdateReveal` just before `beginFrame`; the clock
starts on the first frame that shows the scene (not under the Library). `LoadNow`, a
`DXR_GS_DUMP` run, a failed or cancelled load, viewpoint moves and the platform's reduced-motion setting play nothing,
and `GsShowSceneScope` draws the Library's picture whole. The renderers take the frame with
`setReveal` and then use a second preprocess pipeline (specialization constant `REVEAL`);
without it the everyday pipeline and its work are unchanged. Everything in the motion is a
function of a splat's own centre and of ONE frame taken at the start (never of the eye), the
sort keeps the splats' own depths, and every visibility test judges the dot where it is now.

## OpenXR + Vulkan integration notes

- Uses `XR_KHR_vulkan_enable` (creates own VkInstance/Device).
- Uses `XR_DXR_win32_window_binding` for app-owned HWND.
- Uses `XR_DXR_display_info` (v12+) for display dims + rendering modes.
- Submits a single `XrCompositionLayerProjection` per frame.

**ADOPT the runtime's active rendering mode; never force one at startup.** All
three desktop legs read `XrDisplayRenderingModeInfoDXR::isActive`
(`XR_DXR_display_info` v13) once after `xrCreateSession` and take it, logging
`Startup rendering mode: N (…)`. They used to force mode 1 instead — Windows by
seeding `g_inputState.absoluteRenderingModeRequested = 1`, macOS by firing an
unconditional `xrRequestDisplayRenderingModeDXR`, Linux by **re-asserting its own
mode every frame** for the life of the session. That made every N-view mode
unreachable from outside the process: a panel in Quad logged `Rendering mode
changed 4 -> 1` a moment after startup. A pre-v13 runtime names no active mode
and the app then keeps its own default, still without issuing a request.

Adoption is gated on the active mode being **3D** on every leg: a panel commonly
reports 2D active at startup and stays there until something asks for 3D, and
adopting that verbatim would open this 3D demo in mono. When nothing 3D is
active, mode 1 (the first 3D mode) stands. On macOS and Linux an explicit
`SIM_DISPLAY_OUTPUT` pin takes **precedence over** adoption — it is the only way
an agent can select a mode headlessly, so adoption must not silently override it
(including `2d`, which is how the 1-view atlas gets exercised). The Windows leg
has no such map; there the env var is read by the runtime's sim_display plug-in
and adoption is how it reaches the app.

**Exercising N-view headlessly.** `SIM_DISPLAY_OUTPUT` picks the sim_display mode
for BOTH the runtime and the app's pre-session fallback hint, and the indices must
match `sim_display_device.c`: `2d`/`passthrough`=0, `anaglyph`=1, `sbs`=2,
`squeezed`=3, `quad`=4 (`blend` stays at the historical 3). Keys `0`–`4` select a
mode directly on macOS and Linux (bare `V` no longer cycles: 2D/3D is the
Ctrl+Shift+3 chord on every leg, and a bare `V` only shows a hint). Confirm what actually reached the compositor
with the runtime's `Atlas blit: view_count=…, eff_tiles=…, layer_view_count=…`
WARN, not with the app's own log.

**View configuration: `PRIMARY_MULTIVIEW_DXR`, not `PRIMARY_STEREO` (runtime#1486 / #1500).**
This viewer's per-frame view count comes from the **active DXR rendering mode**
(`xrEnumerateDisplayRenderingModesDXR` + the 1/2/3/V keys), so it can submit 4
views in sim_display's Quad mode. `PRIMARY_STEREO` now means *exactly* 2 views
and the runtime rejects an `xrEndFrame` carrying more, so every leg calls
`DxrSelectViewConfigType(instance, systemId)` once, right after `xrGetSystem()`
and **before** the first `xrEnumerateViewConfigurationViews()`, and feeds that
one variable to every view-configuration-typed call
(`xrEnumerateViewConfigurationViews`, `xrEnumerateEnvironmentBlendModes`,
`XrSessionBeginInfo::primaryViewConfigurationType`,
`XrViewLocateInfo::viewConfigurationType`). The helper probes
`xrEnumerateViewConfigurations` and degrades to `PRIMARY_STEREO` on any runtime
that does not advertise the new type, so it is safe to call unconditionally —
but it needs `XR_DXR_display_info` **enabled on the instance**, which is what
makes the runtime enumerate the type at all.

The helper comes from **displayxr-common** (`common/dxr_view_config.h`) — the one
implementation, not a local copy (runtime#1612). The desktop legs reach it through
`displayxr::rules` (via `sr_common_base`); the Android leg, which does not build
displayxr-common, fetches the same pinned commit sources-only in
`android/src/main/cpp/CMakeLists.txt` and appends its `common/` dir. Keep the two
pins identical. On Windows the
variable is `XrSessionManager::viewConfigType` from `displayxr-common` (which
already routes it into all four calls since v2.13.0); macOS/Linux/Android carry
their own session code and their own variable.

**Render the active views, submit every located view (ADR-041, runtime#1612).**
The number of views *rendered* is clamped to
`min(active mode's view count, xrLocateViews' returned count, views actually
written into `projectionViews[]`, swapchain slice/tile capacity)`, floored at 1
(dropping to `layerCount = 0` blanks the display) and logged **once** per
distinct disagreement — never per-frame (INV-3.1). The projection **layer**
nevertheless carries *every* located view: `DxrAliasInactiveViews` points the
unrendered tail at view 0's subimage. Under `PRIMARY_MULTIVIEW_DXR` the runtime
rejects a shorter layer, so a 2D (1-view) frame submitted as one view is dropped
and the panel keeps its last woven 3D frame — a frozen double image.
`scripts/check_displayxr_app.py` enforces the opt-in and the aliasing.

The **Android leg is stereo-fixed** (`kViewCount = 2` sizes `g_views[]`,
`projection_views[]` and the whole render path). It opts in for uniformity, and
`create_swapchains()` falls back to `PRIMARY_STEREO` if the multiview config
ever reports a count it cannot fill — that path used to be a hard startup
failure. On today's 2-view Android panels both configs report 2 and the
behaviour is bit-for-bit unchanged.

The runtime's VK native compositor handles the rest (atlas → display processor → present). The demo doesn't need to know the chroma-key / weave / DComp internals — those happen runtime-side based on the `XR_DXR_win32_window_binding` flags the demo sets at session create.

**Colour swapchain: `_SRGB` first, on EVERY leg, through `gsChooseSwapchainFormat`.**
The splat renderers write display-referred (sRGB-encoded) bytes into an
`R8G8B8A8_UNORM` intermediate and move them to the swapchain with
`gsCmdBlitToSwapchain` (blit into an UNORM-sibling scratch + `vkCmdCopyImage`,
byte-exact). That is only right on an `_SRGB` swapchain: since runtime v2.21.7
(runtime#1589, format-honest vk_native) an UNORM swapchain is read as LINEAR and
sRGB-encoded on the way to the panel, so the same bytes come out washed out
(authored `(229,182,127)` -> atlas `(243,220,187)`). Through v1.29.0 the Android
leg preferred `{R8G8B8A8_UNORM, B8G8R8A8_UNORM}` while macOS/Linux had moved to
`_SRGB`, so the demo was correct on a Mac and washed out on the tablet.
`gsChooseSwapchainFormat` (3dgs_common/gs_vulkan_utils.h) is now the one choice
for macOS, Linux and Android (Windows chooses through displayxr-common), and
`lint.yml` fails a leg that enumerates formats without it.
A/B: `DXR_SWAPCHAIN_ENCODING=unorm` (app, desktop) reproduces the wash-out;
`DXR_COLOR_LEGACY_UNORM_ENCODED=1` (runtime; Android:
`adb shell setprop debug.xrt.DXR_COLOR_LEGACY_UNORM_ENCODED 1`) restores the old
UNORM passthrough.

## Projection / clip planes

Near/far are **ZDP-anchored and per-eye**. `display3d_compute_view`/`_views` in `common/display3d_view.c` take `(near_offset, far_offset)` — **absolute** offsets, in virtual-display-height (vH) units, from each eye's perpendicular distance to the convergence plane (the virtual display / zero-disparity plane), where `eye_scaled.z` (`ez`) is that distance. Internally `near = ez − near_offset` and `far = ez + far_offset`, clamped so `near ≥ 1e-4` and `far > near` (`display3d_compute_projection` still does the low-level Kooima matrix math from the resolved absolute near/far — unchanged). The offsets are expressed in vH so they're independent of scene scale; `ez` is still needed to position them per-eye. Call-site values: `near_offset = vH` everywhere; `far_offset = 1000·vH` in opaque mode (far effectively at infinity), and **transparent mode passes `far_offset = 0`** so the far plane sits exactly at the ZDP (foreground-only — content behind the display is clipped to avoid see-through artifacts). `vH = tunables.virtual_display_height` (already zoom/scale-adjusted at the call site). The pick path (`display3d_compute_center_view`) just needs a well-conditioned frustum — the unprojected ray is a full line — so it passes `(vH, 1000·vH)` regardless of mode.

> **History:** this was previously a *fraction*-of-`ez` convention (`clip_front`/`clip_back`, `near = ez·(1−f)`, `far = ez·(1+b)`, defaults 0.5/2.0). It moved to absolute vH offsets so the clip band no longer scales with `ez`. Do NOT reintroduce either the old fractions or fixed scene-absolute near/far (e.g. `0.01 / 100.0`) at the call sites.

**Rear depth budget (`XR_DXR_depth_budget`, #100).** `far_offset` above (the `1000·vH` unrestricted / `0` foreground-clip choice) is no longer hand-rolled per call site — it's resolved by `dxr::ResolveClipPlanes(ez, vH, budget, transparent, standalone)` (`displayxr-common`'s `common/clip_policy.h`), called once per eye in `windows/main.cpp` (near the `xrLocateViews` site) and again at the double-click pick site so both windows agree. `budget` is the runtime's advisory, time-ramped `XrRearDepthBudgetDXR` — chained onto `XrViewState::next` via `dxr::ChainRearDepthBudget` only when the runtime advertises `XR_DXR_depth_budget` (`XrDepthBudgetExtAvailable()`); `nullptr` (extension absent, or the app didn't enable it) reproduces the old `far_offset = (transparent && standalone) ? 0 : 1000` rule bit-for-bit. The runtime — not this app — decides *when* the far plane may open behind the ZDP (a neutral desktop behind the window) and ramps it smoothly; the app applies `farOffsetVH`/`clipFar` as-is and adds no smoothing of its own. HUD shows the live state as `rear: <state> <farOffsetVH>vH` via `dxr::RearDepthBudgetStateName`.

**Content-bounds ROI (`XR_DXR_depth_budget` SPEC_VERSION 2, #100 v2).** v1 analysed the whole canvas for a horizontal-disparity cue, which could needlessly close the budget on busy pixels nowhere near the model (e.g. an empty Notepad window's menu/status-bar edges). Every frame, `windows/main.cpp` projects the cached, outlier-trimmed scene AABB (`GsRenderer::getSceneBBox`, cached once per load in `ApplyAutoFitForLoadedScene_locked` — it's an O(N) scan, not something to redo per frame) through each rendered eye's column-major `proj * view` (`view_rig_math.h`'s `vrm_mat4_multiply`; this app's matrices are already GL-convention column-major with NDC y up — `mat4_from_xr_fov`'s `m[11]=-1` — the exact convention `dxr::ProjectAabbToCanvasBounds` expects, so no transpose/flip is needed) into a canvas-normalised union rect, then chains it as `XrContentBoundsDXR` (`dxr::ChainContentBounds`, `displayxr-common`'s `common/content_bounds.h`) onto the frame's `XrFrameEndInfo::next`. No scene loaded → nothing is chained → the runtime falls back to the v1 whole-canvas ROI.

**Content-mask ROI (`XR_DXR_depth_budget` SPEC_VERSION 3) and where its silhouette comes from (#112 / v4).** When the runtime advertises v3, `windows/main.cpp` also chains `XrContentMaskDXR` — an occupancy grid, i.e. the *silhouette* rather than v2's rect. **It is NOT built from the rendered alpha.** It used to be (`g_punch.coverage()`, the same readback that shapes the click-through window region), and that closed a feedback loop: the far clip here is a **per-splat cull in the compute preprocess stage** (`3dgs_common/shaders/preprocess.comp`, mirrored in `adreno_preprocess.comp`), so the rendered silhouette is a smooth monotone function of the budget the runtime published last frame — the runtime then measured the background it had just caused to be revealed and the rear clip oscillated every ~0.6–1.1 s over a text/blank border (#112, runtime#1470). Spec v4 requires the silhouette **as it would render at unrestricted budget**.

So the two artefacts diverge deliberately: `SetWindowRgn` keeps the **clipped** alpha (that one *is* a visual clip — the window must not stay clickable where nothing is drawn), and the mask comes from `GsRenderer`/`GsAdrenoRenderer::readSilhouetteCoverage()`. Both preprocess shaders scatter each surviving gaussian's screen bbox into a small `R8_UINT` storage image (~1 texel per 16×16 render px, ≤128 per side, ~8 KB) **before** the `clip_far` cull — no second dispatch, no second sort, no second render pass; the far cull simply moved below the scatter, and since every test in between is a plain `return` and all `attr[]` writes sit past the last cull, the rendered image is unchanged. The readback clears the image in the same submission, so it holds exactly the union over that frame's views. **Armed per session** (`setSilhouetteCoverage`), never per clip state: a coverage source that changed shape when the clip engaged would jitter on its own. Unavailable (unarmed, no scene, readback failed) → nothing is chained and the runtime falls back to the clip-independent v2 bounds. Android never arms it (no background preview; the budget is pinned clipped), so that path is bit-for-bit unchanged. Exercise the raster on macOS/MoltenVK with `DXR_GAUSS_MASKCOV_TEST=1`, which dumps coverage % plus an ASCII silhouette.

`displayxr-common` v2.11.1's `EndFrame`/`EndFrameWithWindowSpaceLayers` take a trailing `const void* frameEndNext = nullptr` parameter that is written straight to `XrFrameEndInfo::next` — a different chain from `projectionNext` (which chains onto `XrCompositionLayerProjection::next`, not read by `XrContentBoundsDXR`). `windows/main.cpp` passes the chained `XrContentBoundsDXR` pointer (or `nullptr` when the extension is off / no scene is loaded) as that final argument to the shared helpers directly — no local shim needed. HUD appends `roi u0,v0-u1,v1` to the `rear:` line whenever a bounds rect was computed this frame.

**The projection near/far planes do NOT clip splats.** This is the single most important thing to know here. `3dgs_common/shaders/preprocess.comp` projects each splat center to clip space but only ever uses `ndc.xy` (tile binning) and `p_view.z` (sort depth) downstream — it **never tests `ndc.z`**. So the `near_offset`/`far_offset` above only shape the projection matrix's depth range/precision and FOV; they remove nothing. **All geometric clipping is done by explicit view-space `p_view.z` culls in the shader**, driven by separate uniforms (`clip_near`, `clip_far`). `display3d_compute_view` outputs the resolved planes as `Display3DView.near_z`/`far_z`, and the render call sites pass them into `GsRenderer::renderEye(..., clipNearViewSpace, clipFarViewSpace, clipFadeFrac)`. If you change `near_offset`/`far_offset` and see no clipping change, this is why — check that the resolved `near_z`/`far_z` are reaching `renderEye`.

**Soft near clip, hard far clip.** `clip_fade_frac` (default 0.15) applies **only to the near plane**: it turns the near hard cut into an opacity rolloff over a band of width `frac·clip_near`, so splat centers crossing the near plane fade `0→1` over `[clip_near, clip_near·(1+frac)]` rather than pop. `clip_fade_frac = 0` restores a hard near cut. **The far plane is always a hard cut** — splats past `clip_far` are culled outright, no fade band (intentional: the far plane sits at the ZDP in foreground mode and a fade there is unwanted). Either plane `= 0` disables that side. `clip_near` (= `ez − vH`) is active in all modes; `clip_far` (= ZDP) only in transparent/foreground mode (opaque passes `far_z = ez + 1000·vH`, effectively no far cull). The Leia SR weaver still hard-masks the *final composite* alpha to 0/1, so the near fade softens color/density at the near plane, not the outer transparent silhouette. (History: the far plane previously had a symmetric soft fade too; removed 2026-06 — soft near only.)

**Pick respects the same visibility window.** `GsRenderer::pickGaussian(..., viewMatrix, clipNear, clipFar)` rejects double-click/recenter candidates whose **view-space forward depth** `dot(center − eye, fwd)` (fwd = `−(V[2],V[6],V[10])`) falls outside `[clipNear, clipFar]` — the same window the renderer clips to — so splats clipped in front of the near plane (or behind the ZDP in foreground mode) can never be focused. It uses forward depth, not ray-parameter `t`, so it's correct for off-axis rays. A full ray miss returns `false` → no recenter. The call sites pass `centerView.near_z` and (transparent only) `centerView.eye_display.z` as the far plane.

## Depth-aware cursor (`XR_DXR_cursor_depth`)

The runtime draws the cursor in front of content that pops out of the glass
(runtime ADR-046 Amendment 2); the app supplies only the depth under the
pointer. Adoption follows the modelviewer pilot (its `docs/depth-cursor.md`):
`dxr::CursorDepth` from displayxr-common v2.29.0, wired per leg through
`common/gs_cursor_depth.h` (`gsdemo::CursorDepthAdoption`: opt-out
`DISPLAYXR_CURSOR_DEPTH=0`, scripted pointer `DISPLAYXR_CURSOR_DEPTH_UV=u,v`,
throttled cost line). Windows is wired but inert until the D3D compositors draw
the cursor (runtime #1944).

**The depth source is `GsSplatRayCaster` (`3dgs_common/gs_raycast.h`), NOT
`pickGaussian`.** The pick returns the splat *centre* nearest the ray — haze in
front or a back-face splat — and is O(N) per ray. The ray cast returns where the
front-to-back alpha composite first reaches 0.5 opacity (each splat evaluated
exactly as the rasteriser composites it: peak Gaussian along the ray, 0.99
clamp, 1/255 floor; splats < 0.1 opacity and floaters left out), walked through
an implicit 8-ary BVH over Morton-sorted splats with a front-to-back node heap.
It is exact against a brute-force composite (`gs_raycast_probe` checks it).
Both renderers hand their CPU vertex copy, after upload, to a worker that builds
it (`setCursorRayCast(true)` BEFORE `loadScene()`; off = no memory, no work).
The leg refreshes `CursorSceneState` every frame: the rig forward, the near cull
(display rig `ez - vH`; camera rig `kGsCameraRigNearM`) and the camera-rig orbit
as an inverse model transform. Rays are in the locate space; an affine map keeps
`t`.

Precision trap kept in `evalSplat`: re-origin the ray at its Euclidean closest
approach before applying `S^-1` (and use doubles) — a flat surfel's `S^-1` is
~1e4 along its normal and `c - b²/a` on the long vector cancels, reporting
splats 7σ off the ray as opaque hits.

## Transparency support

The DisplayXR runtime since **v1.3.0** (the [v1.3.0 release](https://github.com/DisplayXR/displayxr-runtime/releases/tag/v1.3.0) added it; any current runtime supports it) provides Vulkan transparent-window support via a VK→D3D11 KMT-shared-texture → DComp + flip-model swapchain bridge. App-side contract:

1. HWND created with `WS_EX_NOREDIRECTIONBITMAP` + null background brush.
2. `XrWin32WindowBindingCreateInfoDXR.transparentBackgroundEnabled = XR_TRUE` and `chromaKeyColor = 0` (DP picks default magenta) at session create.
3. Scene clears to `RGBA(0,0,0,0)` in regions that should be transparent.
4. Projection layer in `xrEndFrame` sets `layerFlags |= XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT`.

Reference Vulkan app with these patches: `cube_handle_vk_win` in the runtime repo (`test_apps/cube_handle_vk_win/{main.cpp, xr_session.cpp, vk_renderer.cpp}` under `displayxr-runtime`).

Anti-aliased edges become hard-mask alpha on Leia hardware (fundamental SR-weaver limitation — alpha is 0 or 1, no in-between).

## Coding conventions

- C++17 / Vulkan 1.0+, Objective-C++ on macOS.
- Naming: `lower_snake_case` for files/functions, `PascalCase` for C++ classes/structs.
- **Multiview-first language**: use `tile`, `view`, `atlas`. NEVER `stereo`, `left+right eye`, or `SBS` in new code, comments, docs, or chat.
- Logging via the demo's existing macros (see `common/logging.h` if present, or follow the pattern in surrounding code).

## Build quirks

The CMakeLists has historically broken on dev paths with spaces (e.g. `C:\Users\Sparks i7 3080\...`). Two specific fixes were applied previously; check `git log -- CMakeLists.txt 3dgs_common/CMakeLists.txt windows/CMakeLists.txt` for prior space-in-path patches before assuming the build works on a fresh clone in a quoted-path workspace. If `scripts\build_windows.bat` fails with a path-quoting error, that's the symptom.

**Dev-build dependency rule (don't regress).** `scripts\build-with-deps.bat`
**auto-provisions the OpenXR loader**, pinned to the same spec rev as the vendored
`openxr_includes/` headers (`XR_CURRENT_API_VERSION`, currently 1.1.51) — never
hardcode an SDK path (`C:/dev/openxr_sdk`, `C:/VulkanSDK/<ver>`); Vulkan comes
from the `VULKAN_SDK` env. A fresh clone must build with only VS 2022 + Ninja +
the Vulkan SDK. Keep all three pins equal: CI (`build-windows.yml`) == dev script
== header rev. This is a **dev clone-and-build** concern only — the released
installer always provisioned the loader via CI and bundles `openxr_loader.dll`
next to the exe, so it was never affected. (Fixed in #46; the broken script was
inherited from the modelviewer bootstrap.)

## Releasing

Each demo cuts its own release tag (`vX.Y.Z`) on its own cadence. The
preferred path is the user-level `/dxr-release` skill — it detects
this repo, tags HEAD, watches CI, and reports the dispatched bump +
installer mirror outcome. Manual fallback: `git tag -a vX.Y.Z -m ... && git push origin vX.Y.Z`.

**CI runs on every PR + push to main, not just tags.** `build-windows.yml` and `build-macos.yml` trigger on `pull_request` + `push:main` (build-validation — they compile the app + installer on both platforms with a placeholder version, and publish nothing) as well as on `v*` tags (release: build + attach installers + dispatch the bump). So every PR is build-checked on both platforms before merge — keep both workflows green. The release-attach + `DispatchVersionsBump` steps stay gated on a `v*` ref.

**Automatic versions.json bump on tag push.** As of 2026-05, this
repo's `build-windows.yml` ends with a `DispatchVersionsBump` job
that fires a `repository_dispatch` at
`displayxr-runtime/versions-bump.yml` with `field: "gauss_demo"`.
The runtime side updates `versions.json[gauss_demo]` AND mirrors the
file to `displayxr-installer/main`, so the dev orchestrator and the
meta-installer bundle both pick up the new pin within ~30 s of
build completion — no manual PR to either repo.

Full spec:
[`displayxr-runtime/docs/specs/runtime/versions-json-autobump.md`](https://github.com/DisplayXR/displayxr-runtime/blob/main/docs/specs/runtime/versions-json-autobump.md).

## Testing

The dev machine has a Leia SR Windows display. After build, launch the produced `.exe` directly — no env var needed (the runtime is registry-resolved).

For autonomous transparent-window pixel inspection (when transparency lands): use `BitBlt` from the desktop window DC, NOT `PrintWindow`. PrintWindow returns opaque black for DComp-composed transparent windows.

## Testing the dev build inside the DisplayXR Shell launcher

Workspace controllers (the DisplayXR Shell, third-party verticals) discover apps via manifests under two registered-mode dirs (per `docs/specs/displayxr-app-manifest.md` in the runtime repo, §5):

```
%LOCALAPPDATA%\DisplayXR\apps\          ← per-user, wins precedence
%ProgramData%\DisplayXR\apps\           ← system-wide, written by this demo's installer
```

The production installer (`installer\DisplayXRGaussianSplatInstaller.nsi`) writes a system-wide manifest pointing at `C:\Program Files\DisplayXR\Demos\GaussianSplat\gaussian_splatting_handle_vk_win.exe` — i.e. the **installed** binary, not your local dev build.

To make the shell launcher route to your **dev build** without uninstalling/reinstalling:

```bat
scripts\build_windows.bat
scripts\dev_register.bat
```

`dev_register.bat` drops a `%LOCALAPPDATA%\DisplayXR\apps\gaussian_splatting-dev.displayxr.json` with `exe_path` pointing at this repo's `build\windows\gaussian_splatting_handle_vk_win.exe`. Per the spec's dedup rule, `%LOCALAPPDATA%` wins over `%ProgramData%`, so the shell tile launches the dev binary. Restart the shell (or toggle the workspace) to pick up the new tile.

To remove the dev override (shell falls back to the installed `%ProgramData%` entry):

```bat
scripts\dev_register.bat --unregister
```

The build script itself does NOT auto-register — registration is opt-in to keep the build hermetic.

## Sibling repos

| Repo | Purpose |
|---|---|
| [`displayxr-runtime`](https://github.com/DisplayXR/displayxr-runtime) | The runtime. Public. Releases ship `DisplayXRSetup-*.exe`. |
| [`displayxr-shell-releases`](https://github.com/DisplayXR/displayxr-shell-releases) | Shell installer releases (optional add-on, not required by this demo). |
| [`displayxr-unity`](https://github.com/DisplayXR/displayxr-unity) | Unity plugin (`com.displayxr.unity`). Not used by this demo. |
| `displayxr-demo-<name>` | Other standalone demos with independent evolution. |

## MCP atlas capture (agent-side debugging)

`.mcp.json` registers the `displayxr` MCP server — the DisplayXR MCP adapter
installed by `DisplayXRMCPSetup` (`HKLM\Software\DisplayXR\Capabilities\MCP`).
When that capability is installed, **every OpenXR app process hosts an
in-process MCP server**, so a running `gaussian_splatting_handle_vk_win` exposes:

- `capture_frame` — writes the composed atlas as
  `%TEMP%\displayxr-mcp-capture-<pid>-<frame>.png` and returns the path
  (modes: `post-compose` default, `projection-only`). Read the PNG to see
  exactly what the display processor receives, per tile.
- `diff_projection`, `get_kooima_params`, `get_submitted_projection`,
  `get_display_info`, `get_runtime_metrics`, `tail_log`.

Workflow:

1. **Launch the app first**, then start the Claude session — or run `/mcp` →
   reconnect `displayxr` after launching (the adapter binds at spawn time).
2. `--target auto` attaches shell → service → unique app PID. If more than
   one OpenXR app is running, pin it: change args to `--target pid:<pid>`.
3. Call `capture_frame`, then Read the returned PNG path.

Non-Windows: set `DISPLAYXR_MCP_ADAPTER` to the adapter's install path before
launching Claude (the `.mcp.json` default is the Windows path).
