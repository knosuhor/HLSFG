# HLSFG

Custom **frame generation provider for OptiScaler** implementing the
`nvngx_dlssg` replacement contract (`custom/<name>/dlssg`). HLSFG runs
Lossless Scaling's frame generation shaders directly on the game's D3D12
device and drives them through the DLSS-G input contract OptiScaler hands
to FG providers, with game-agnostic HUD handling layered on top.

The project goal is explicitly **not** single-game tuning: HLSFG should
work wherever other OptiScaler nvngx replacements (FSR3, ANR) work.

Status: end-to-end generation validated in real Streamline 2 titles
(Cyberpunk 2077, Control) at 2x, which is the only cadence the measured
host contract hands over today (one `OutputInterpolated` per Evaluate, no
`MultiFrameIndex`; see the limitations). See `docs/CONTRACT.md` for the
measured contract.

## What it does

- **LSFG backend** (default in games): extracts the LS 3.2.1 shader bank from
  a locally installed `Lossless.dll` at runtime (nothing ships in this
  repository) and runs the lsfg-vk v2.0.0-dev flow/generate graph natively
  on the caller's D3D12 device. One Evaluate per real frame produces the
  interpolated slot for the `[OutputInterpolated, OutputReal]` present pair;
  `OutputReal` is always refreshed with the current real frame (intermediate
  frames never shift real slots back in time).
- TYPELESS-safe pipeline: games that tag inputs `R8G8B8A8_TYPELESS` (or the
  B8G8R8A8 / R10G10B10A2 families) run the same graph via concrete-view
  casting; no silent fallbacks on format aliases.
- **Trusted inputs**: the tagged HUD-less capture is used exactly as the
  host delivers it (per the Streamline tagging contract, hosts may keep
  flat/stale tags alive during intro/menu/cutscene phases; that is the
  host's prerogative, not data to rule on). No quality verdicts, no
  readback probes, no byte re-interpretation.
- **HUD recomposition, five modes** (picked per frame in guide priority
  order: UI tags first, then hudless delta, then temporal):
  - *hudless delta* (default): with a tagged HUD-less capture the UI
    coverage is `|backbuffer - hudless|` (dilated by one texel); covered
    pixels are taken from the real frame, i.e.
    `out = lerp(interp, backbuffer, mask)`. Never an additive layer: the
    delta carries `-UI.alpha * hudless`, so adding it would leave the
    scene's motion difference inside the HUD and strobe on every second
    presented slot.
  - *UI Color and Alpha* (`DLSSG.UI`): exact recomposition with the
    Streamline blending formula `out = UI.rgb + (1 - UI.a) * interp`.
  - *UI Alpha* (`DLSSG.UIAlpha`, preferred by the guide when both UI
    tags exist): exact when hudless is also tagged
    (`out = present + (1 - A) * (interp - hudless)`), approximate
    otherwise (`lerp(interp, present, A)`).
  - *temporal mask* (experimental, off by default): when no hudless is
    tagged, pixels that did not change between consecutive real frames are
    pinned to the current real frame instead of being interpolated. Being a
    per-pixel threshold without temporal state it can judder in low-contrast
    motion; it is opt-in (`TemporalUi`).
- **Input preview**: the tab can write a diagnostic straight to both FG
  outputs - the raw tagged HUDLess capture, or "Detected UI", the pixels the
  composite takes from the real frame on black. The
  raw `DLSSG.UI` / `UIAlpha` tags are not previewable: OptiScaler forwards
  them only on its Vulkan path, so they never arrive on D3D12.
- **Plugin tab** in the OptiScaler menu: flow scale (pinned or tracking
  the FrameGen multiplier), UI recomposition toggle, temporal mask
  toggle, input preview, log toggle, persisted in `[Plugin.HLSFG]`.

## Requirements

- **OptiScaler master** (custom provider support; released 0.9.5-final has
  none).
- For `FGOutput=dlssg`: full `streamline/` folder next to OptiScaler.
- A legally installed **Lossless Scaling** on the machine (the DLL is located
  in the default Steam install roots or can be pointed at explicitly); the
  202 `RT_RCDATA` shader resources are extracted at runtime.
- Game side: Streamline 2 title with native DLSS FG, run through
  OptiScaler's `dxgi.dll`. D3D12 only; the Vulkan surface is stubbed until
  phase 2.

## Install into a game

1. Build -> `nvngx_dlssg.dll` (the output name is part of the contract).
2. `<game OptiScaler folder>/custom/HLSFG/dlssg/nvngx_dlssg.dll`
3. `OptiScaler.ini`:
   ```ini
   [FrameGen]
   FGNvngxReplacement=HLSFG
   Enabled=true
   FGInput=dlssg
   FGOutput=dlssg

   [Plugin.HLSFG]
   Flow=             ; empty = track FrameGen multiplier, else pin 1..4
   UiComposite=true
   InputPreview=0     ; 0 off, 1 hudless, 2 UIAlpha, 3 UI Color+Alpha
   ```
4. Enable the game's native DLSS frame generation option.
5. Log lands next to the dll as `hlsfg.log`.

## Build

MSVC via CMake (VS 2022):

```bat
cmake -B build && cmake --build build --config Release
```

NGX SDK headers are fetched from OptiScaler's vendored copy (see the CI
workflow). The repository carries no NVIDIA or Lossless Scaling files.

## Layout

```
src/ngx_exports.cpp    NGX surface: 22 exports + OptiPluginInit
src/plugin.cpp         settings tab, [Plugin.HLSFG] persistence
src/backends.{h,cpp}   IFGBackend seam (single LSFG instance)
src/lsfg_backend.*     LSFG graph on the caller's device, input
                       preview, present-contract output handling
src/lsfg/              shader bank extraction + graph pipeline
src/ui_composite.*     five UI composite modes (hudless delta, UI tags,
                       temporal mask)
docs/CONTRACT.md       measured OptiScaler contract, source references
docs/PHASES.md         historical phase roadmap
```

## Known limitations (honest list)

- No tagged hudless means the HUD is interpolated with the world: it can
  warp/smear during camera motion (same class of artifact as any FG without
  a UI layer). OptiScaler's own `FGDisableHudless` converges to the same
  state: nulling the tag gives the identical pipeline.
- `DLSSG.UI` / `UIAlpha` are consumed for exact UI recomposition when a
  host tags them (modes 2/3/4). Measured: OptiScaler forwards them only on
  its Vulkan paths and its D3D12 DLSS-G input set for a real game carries
  only depth, velocity and hudless, so on D3D12 these modes stay dormant.
  The coverage mask the hudless path uses is inspectable via the tab's
  "Detected UI" preview (the UI pixels, everything else black).
- Subrect (`*SubrectBaseX/Y`, `*SubrectWidth/Height`) parameters are
  logged when present but not handled yet; titles presenting via
  subrects fall back to whole-frame paths.
- **Multi frame is opt-in and 2x is the default**: the provider reports
  `DLSSG.MultiFrameCountMax` = 1, so the FrameGen tab offers 2x. Per-slot
  multi frame up to 6x is implemented (one call per generated frame at phase
  `i/(N+1)`) and is now confirmed clean from x2 to x6 on a real host
  (user-verified 2026-12-01) - the judder that used to appear above x2 was a
  composite descriptor-ring depth bug, fixed. It stays behind the ini key
  `ReportedMaxFrames` (1..5) because it is the least tested path and it is
  also what enables Streamline's Dynamic MFG, which changes the frame count
  every few frames - workable now (the graph grows instead of rebuilding),
  still the thinnest ice.
- Moving UI (counters, markers, animated bars) is shown from the current
  real frame inside a generated slot, so it steps at the real-frame rate
  against an interpolated world until a temporal UI mask with state
  exists (backlog 1).
- The temporal UI mask is experimental and disabled by default (see above).
- Vulkan surface is phase 2.

## Licensing notes

- Own code: GPL-3.0-or-later (matches OptiScaler, enables code sharing with
  lsfg-vk).
- `include/optiscaler_plugin.h` is MIT (OptiScaler plugin SDK), vendored.
- NGX SDK headers are fetched at build time from OptiScaler's vendored copy;
  not stored here.
- Lossless Scaling resources are **never** redistributed: the shader bank is
  extracted at runtime from the user's own installation.
