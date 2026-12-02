# CLAUDE.md — displayxr-demo-earthview

Guidance for Claude Code when working in this repository.

## What this is

**EarthView** — a streaming 3D city viewer for the DisplayXR runtime, built on
Google Map Tiles API **Photorealistic 3D Tiles** via **cesium-native**.
OpenXR `_handle`-class client app, Vulkan, structurally cloned from
`displayxr-demo-modelviewer`. Spec: `PRD.md`. Milestones: PRD §9
(M0 spike ✅ → M1 macOS ✅/in-progress → M2 Windows → M3 Android → M4 release).

## Layout

```
CMakeLists.txt        # root dispatch: cesium-native + common + tiles_common + macos
common/               # displayxr-common FetchContent (HUD, input, dxr_math)
tiles_common/         # scene layer: cesium glue + VK tile renderer + geo math
│   tile_engine.{h,cpp}      # Tileset wrapper, accessor, credits, ViewState
│   tile_renderer.{h,cpp}    # IPrepareRendererResources + unlit draw
│   tile_raycast.{h,cpp}     # per-tile CPU BVH (built at tile load) — the
│                            #   depth-aware cursor's ray cast (docs/depth-cursor.md)
│   earthview_cursor_depth.h # the legs' shared XR_DXR_cursor_depth adoption
│   geo_math.{h,cpp}         # ECEF/ENU doubles, RTC, GeoCamera, bookmarks
│   model_vulkan_utils.{h,cpp} # buffer/image upload (from modelviewer, verbatim)
│   shaders/tile.{vert,frag}   # unlit textured, sRGB (glslangValidator → .h)
macos/                # Cocoa + MoltenVK + OpenXR shell (from modelviewer)
openxr_includes/      # vendored OpenXR + DisplayXR extension headers
spike/                # M0 headless proof — STANDALONE project, not in root build
third_party/cesium-native/  # v0.61.0 clone (gitignored; see README)
```

`spike/main.cpp` is the canonical reference for the cesium integration
(accessor, settle, tile iteration, Y-up→Z-up, RTC proof). Don't delete it.

## Non-negotiable integration facts (M0-proven — do not rediscover)

1. `Cesium3DTilesContent::registerAllTileContentTypes()` once at startup or
   glb tiles silently never load.
2. glTF is Y-up, ECEF is Z-up: premultiply `(x,y,z)→(x,-z,y)` onto
   `Tile::getTransform()`; `forEachPrimitiveInScene` does NOT bake it.
3. cesium-native propagates the root `key=` to children itself.
4. Settle = tiles with `isRenderContent()`, not empty queues.
5. Float32 RTC is safe (0.0009 px): tile-local float verts + per-tile double
   matrix product cast to float once per frame. Anchor changes never touch
   GPU memory.
6. Memory self-caps (~517 MB Paris); tune via `TilesetOptions` for Android.
7. v0.61 `IPrepareRendererResources`: `prepareInLoadThread` = worker thread,
   CPU-only staging; `prepareInMainThread` + `free` are **always on the
   `Tileset::updateView` thread** → all Vulkan on the render thread, no locks.

## API key (never commit, never bake into installers)

`GOOGLE_MAPS_API_KEY` env var, else `key=...` in `earthview.ini` at repo root
(gitignored). One root.json request per launch ≈ free tier. Attribution HUD
(Google logo + per-tile copyright) is **launch-blocking policy** — always on.

**Keyless = the bundled Paris sample** (`docs/paris-sample.md`): IGN open data
(Licence Ouverte 2.0) as a local 3D Tiles set, fetched at build time from the
pin in `paris_sample.lock` (SHA-256 checked) and placed next to the exe. No
key dialog on launch; a chip offers it. `tiles_common/sample_guard.*` owns the
soft bounds + once-per-episode edge hint; `GeoNav::sampleMode` keeps every
bookmark on the sample. Its tile transforms are in the glTF Y-up frame because
the renderer composes `yUpToZUp() * getTransform()`. Dev: `EARTHVIEW_SAMPLE=1`
forces it with a key set; `HOME=<empty dir>` + unset `GOOGLE_MAPS_API_KEY`
reproduces a keyless first launch on macOS without touching your saved key.
**The sample is offline by construction** — its tileset gets a file-only
accessor (no curl), and a keyed launch whose Google `root.json` fails or times
out falls back to it inside `TileEngine::update()`; the legs re-read
`usingSample()` each frame. Guarded by `tests/sample_offline_test.cpp`, which
CI runs with outbound networking removed. A "keyless" report that behaves
like it needs the network is usually a saved key: check
`%APPDATA%\DisplayXR\EarthView\earthview.ini` (Windows) /
`earthviewKeyConfigPath()` first.

## Build & run (macOS)

```bash
# one-time: clone cesium-native v0.61.0 into third_party/ (see README)
./scripts/build_macos.sh          # loader + cmake build → build/macos/earthview_handle_vk_macos
./scripts/run_macos_dev.sh        # runs against the runtime dev package
                                  # (~/Documents/GitHub/displayxr-runtime/_package/DisplayXR-macOS)
                                  # or an installed runtime; DISPLAYXR_RUNTIME_DIR overrides
```

Lint before calling work done:
`python3 ~/Documents/GitHub/displayxr-runtime/scripts/check_displayxr_app.py .`

### Build (Linux — build-green only, issue #19)

```bash
# one-time cesium-native clone happens automatically inside the script
./scripts/build_linux.sh          # loader (release-1.1.43) + cmake → build/linux/earthview_handle_vk_linux
./scripts/run_earthview_linux.sh  # dev run vs a Linux runtime (on-screen pass only — Phase-3 gated)
```

`linux/main.cpp` is a **handle app with one binary for X11 and native Wayland**.
It runs Vulkan (system `libvulkan`) + an OpenXR session + cesium tile
streaming. Its window is displayxr-common's `displayxr::linux_window`, the one
Linux window implementation, shared with the runtime's test apps and the other
demos. **Never copy window code back into this repo.**

The platform is chosen by capability at startup with
`--platform=x11|wayland|auto`. The default `auto` picks native Wayland when
the compositor is ready and X11 otherwise. The helper passes
`XR_DXR_xlib_window_binding` or `XR_DXR_wayland_surface_binding`. The window
carries the shared header bar, whose drag is phase-snapped on X11. Input is
B, to cycle bookmarks. With no window system the app falls back to
hosted-NULL.

`--frame-stats` logs frame time periodically. `.github/workflows/build-linux.yml`
compiles it. The OpenXR **loader pin is `1.1.43`** (equal in
`scripts/build_linux.sh` + `linux/CMakeLists.txt` FetchContent fallback + CI);
the vendored `openxr_includes/` headers are newer (1.1.51) — that drift is
expected on Linux, unlike the macOS/Windows legs which pin the loader to the
header rev.

### Self-capture for autonomous verification (macOS vk_native)
`xrCaptureAtlasDXR` (the **I** key) is unreliable on the macOS vk_native
runtime and `screencapture` needs TCC the agent lacks. Use the built-in
**in-app PNG dump** instead:
```bash
rm -f /tmp/earthview_dump.png
DXR_DUMP=400 ./scripts/run_macos_dev.sh > /tmp/log 2>&1 &   # dump eye 0 at frame N
until [ -f /tmp/earthview_dump.png ] || ! pgrep -qf earthview_handle; do sleep 1; done
pkill -f earthview_handle      # then read /tmp/earthview_dump.png
```
`TileRenderer::dumpColorTarget()` (`tiles_common/tile_renderer.cpp`) copies the
internal color target → `stbi_write_png` (impl comes from displayxr-common —
forward-declare, never re-`#define`). The dump is **mono eye 0** (no anaglyph
overlay → clearer for geometry/coverage debugging). Pair with the per-frame
`tiles:` LOG_INFO (scale `s`, `targetDist`, near/far, alt, drawn/skip counts).
Frame 400 ≈ 10 s (cold); use larger N for a warmed view. `EV_ELEV` / `EV_DIST`
env vars force a bookmark framing to reproduce a reported pose.

## Conventions

- DisplayXR app invariants: `displayxr-runtime/docs/guides/displayxr-app-rules.md`
  (one worst-case swapchain, per-mode tiles via `subImage.imageRect`,
  `XR_DXR_view_rig` poses used directly, sRGB).
- Tile selection runs ONCE per frame with a center-eye camera; both views draw
  the same selected set.
- **ADOPT the runtime's active rendering mode; never force one at startup.**
  `windows/main.cpp` reads `XrDisplayRenderingModeInfoDXR::isActive`
  (`XR_DXR_display_info` v13, captured into `xr.currentModeIndex` by
  `windows/xr_session.cpp`) and takes it, logging `Startup rendering mode: N (…)`.
  It used to seed `absoluteRenderingModeRequested = 1` unconditionally, which
  fired `xrRequestDisplayRenderingModeDXR(1)` on the first frame and OVERRODE the
  panel — a display in Quad logged `Rendering mode changed 4 -> 1` and the 4-view
  path never ran. Adoption is gated on the active mode being 3D (a panel commonly
  reports 2D active at startup and stays there until asked for 3D; adopting that
  would open this 3D demo in mono), falling back to mode 1 otherwise.
  **The macOS and Linux legs still force mode 1** — same fix, not yet applied.
- Doubles live in `geo_math` only; the frame loop sees per-tile `float[16]`.
- Releases: `/dxr-release earthview vX.Y.Z` from the runtime hub repo (M4).
- **Dev-build dependency rule (don't regress).** `scripts/build_windows.bat` +
  `scripts/build_macos.sh` **auto-provision the OpenXR loader**, pinned to the
  vendored `openxr_includes/` spec rev (`XR_CURRENT_API_VERSION`, currently
  1.1.51) — never hardcode an SDK path (`C:/dev/openxr_sdk`, `C:/VulkanSDK/<ver>`);
  Vulkan defaults to the `VULKAN_SDK` env (the `OpenXR_ROOT` / `VULKAN_SDK_PREFIX`
  overrides still win). A fresh clone must build with only the toolchain + Vulkan
  SDK (+ the one-time cesium-native clone). Keep CI (`build-windows.yml`) == dev
  script == header rev. Dev-only — the released installer always provisioned via
  CI and bundles `openxr_loader.dll`, so it was never affected. (Fixed in #11.)
