# AGENTS.md

Working notes for anyone (human or agent) touching this repository. Read
before changing code. Keep this file current when a stage changes.

## Project goal (do not lose this)

HLSFG must stay **game-agnostic**. The target is compatibility parity with
other OptiScaler nvngx replacements: everywhere FSR3 / ANR work under
OptiScaler, HLSFG should work too. Measuring in one game is fine; tuning
constants, thresholds or heuristics for one game is not. Per the 5.2
tagging contract, never conclude that a game's Streamline data is
incomplete or garbage: if other providers work there and the game
supports DLSS-G, the integration is possible and the fix belongs on our
side. Every per-game observation should be generalized into either
(a) contract handling, (b) principled input handling, or (c) a
documented, opt-in experiment.

## Current stage (Dec 2026)

The LSFG backend (LS 3.2.1 shader bank + lsfg-vk graph semantics,
D3D12-native) generates real intermediate frames in Cyberpunk 2077 and
Control at 4K with the DLSS-G present contract. The backend selection
(phase 0 passthrough / phase 0.5 blend) was removed on 2026-11-26:
LSFG is the only backend, the old phase backends are deleted.

Validated on real hosts:

- Cyberpunk 2077: FG works. CONFIRMED 2026-11-25/26 (preview-verified):
  the hudless tag is healthy in gameplay; the "HUDLess" preview mode
  shows the game image 1:1 without HUD. Flat near-white tagged content
  on pre-menu intro/logo screens is contract-consistent host behavior
  (hosts are supposed to null tags outside gameplay and often keep
  flat/stale content tagged instead, see the contract reference below).
  Evaluate/DLSSG runs a few seconds on those screens, goes idle at the
  menu, and re-activates near the end of level loading.
- Control: R10G10B10A2 path runs (typed UAV stores). CONFIRMED 2026-11-26
  (user-verified in-game): the hudless tag is healthy in gameplay, same
  pattern as Cyberpunk; flat white/black tagged content appears only on
  menus/cutscenes/intro-like screens. The earlier "hudless frozen frame"
  diagnosis is RETRACTED, same non-gameplay phase artifact.
- NVIDIA Streamline sample: contract validation host.

The visible behavior users care about: motion is interpolated (no judder
from duplicated slots), no UI strobe from the hudless delta, sharp HUD
via composite mode 0 whenever the host tags a hudless.

2026-12-01 (user-verified, Cyberpunk): the intermittent judder that appeared
at x3 and up and only with the hudless tagged is GONE at every multiplier
from x2 to x6. Cause: the composite's descriptor ring was one set per
CALL while the pass runs once per GENERATED FRAME (`kSets` 3 -> 16) and a
slot the composite skipped stayed unwritten, showing the previous group's
frame. Both are covered by invariants below; the failure mode is worth
remembering because it looked exactly like a phase/ordering bug and was
invisible to every offline phase measurement.

### 2026-11-27 review: the reported "flicker / see-through UI / judder"

A full review of the provider against the measured contract, the guide,
OptiScaler master and lsfg-vk v2 (see the invariants below, which were
added by it) found the graph port itself correct - the visible defects sat
in the layer around it:

- composite mode 0 ADDED the hudless delta instead of replacing the UI
  pixel, i.e. it was wrong by `A * (interp - hudless)` on every UI pixel
  (see-through HUD, strobe on alternating slots), and its 2% threshold
  fired on dithered/noisy scene pixels (sparkle). Fixed: replacement plus
  a 1-texel dilated mask, and a 2/255 floor on the threshold.
- `DLSSG.Reset` was never read: temporal state survived scene cuts.
- `DLSSG.MultiFrameCountMax` reported the configured multiplier although
  one generated frame per call is all the host hands over.
- the ring mixed hudless and backbuffer groups across tag changes.
- one descriptor slot served every generate dispatch and every UI pass,
  rewritten while in flight (and, from 2 generated frames on, for all
  frames of one call - only the last slice would be written).
- extent/format changes were not handled (stale graph, mismatched copies).

### Input policy (2026-11-26 directive, do not regress)

Never issue verdicts that a game's Streamline integration is incomplete
or delivers garbage data. If other providers work under OptiScaler in a
game that officially supports DLSS-G, our integration is possible; any
observed anomaly is OUR contract handling to fix, not the host's data.
Concretely:

- The tagged HUDLessColor is trusted whenever present. The old garbage/
  stale "sanity verdicts" (startup content + periodic freshness probes)
  were REMOVED; there is no hudless drop path anymore.
- Flat/stale hudless content during intro/menu/cutscene phases is
  contract-consistent (guide 5.2: hosts should null tags outside
  gameplay; many do not) and must never be treated as a data problem.
- The hudless byte-polarity (invert) feature was REMOVED on 2026-11-26
  (evening). "Complemented storage" was a phantom: it came from the
  same flawed ROI vote reading intro-phase content (flat white hudless
  vs dark intro backbuffer), and the raw-preview verification proved the
  tag is stored direct in both hosts. After the verdict removal the vote
  misfired on its own (log 22:39: "L1 direct=0.89 inverted=0.11 ->
  invert ON" during intro), which would have fed a negated hudless to
  the graph for a whole session. The tagged input is now used byte-exact
  as delivered; no readback probes remain.
- The tab's Input preview dropdown (Off / HUDLess / UI Alpha / UI Color
  and Alpha) writes the raw input to both outputs for live inspection;
  absent inputs log once and fall through to the normal pipeline.

## Streamline DLSS-G contract reference

Distilled from NVIDIA Streamline `docs/ProgrammingGuideDLSS_G.md`
(v2.14.16). This is the authoritative contract our nvngx provider is
standing in for; consult it before inventing heuristics. Facts below are
from the guide, with HLSFG implications noted.

### Verified nvngx parameter names (2026-11-26)

Extracted as strings from the host-side bridge `sl.dlss_g.dll` in the
Cyberpunk install (NVIDIA's own Streamline-to-nvngx adapter), so these
are the parameter names the REAL DLSS-G consumes, not guesses:

- `DLSSG.HUDLess`, `DLSSG.Backbuffer`, `DLSSG.Depth`, `DLSSG.MVecs`,
  `DLSSG.OutputReal`, `DLSSG.OutputInterpolated`,
  `DLSSG.OutputDisableInterpolation` (all already handled).
- UI: `DLSSG.UI` (UI Color and Alpha) and `DLSSG.UIAlpha` (UI Alpha).
  There is NO "uiColorAlpha"-style key; UIColorAndAlpha is the SL
  buffer TYPE (kBufferTypeUIColorAndAlpha), which the bridge maps to
  `DLSSG.UI`. Related flags: `DLSSG.UserInterfaceRecompositionEnabled`,
  `DLSSG.MenuDetectionEnabled`.
- `DLSSG.NoWarp` (SL type kBufferTypeNoWarpMask) and
  `DLSSG.BidirectionalDistortionField` (+ LowPrecision Scale/Bias).
- Per-resource subrect keys exist for EVERY input:
  `<Input>SubrectBaseX/BaseY/Width/Height` for Backbuffer, HUDLess,
  UI, UIAlpha, Depth, MVecs, NoWarp, BidirectionalDistortionField.
- Camera constants are passed as plain DLSSG.* params (CameraFwd/Right/
  Up/Pos, ViewToClip matrices, FOV, Near/Far, JitterOffset...), i.e. the
  ASCD inputs live on this surface too when the host provides them.
- The bridge itself warns: "Neither kBufferTypeHUDLessColor,
  kBufferTypeUIAlpha, nor kBufferTypeUIColorAndAlpha tag provided",
  confirming the three UI-layer options.

### Required inputs and their semantics (guide 5.0/5.1)

- Required per frame: backbuffer (auto via SL proxy swap chain), depth,
  motion vectors. Hudless + a UI buffer are optional but "critical for
  best image quality" when interpolated UI would distort.
- **Hudless**: scene color BEFORE any UI/HUD, same color space and
  post-processing as the backbuffer, full viewable scene. Size must match
  the backbuffer (when no explicit extents are provided).
- **UI Alpha** (preferred, single channel) OR **UI Color and Alpha**
  (4ch). If both are tagged, SL uses UI Alpha. Requirements:
  - 0.0 for pixels with no UI, non-zero where UI exists;
  - must respect the standard blending formula
    `Final.RGB = UI.RGB + (1 - UI.A) * Hudless.RGB`;
  - when UI color is provided, RGB must be PRE-MULTIPLIED by alpha.
  - HLSFG: this formula is the principled basis of composite mode 0;
    `(bb - hudless)` recovers the additive UI layer without any UI tag.
- With Hudless + UI tagged, hosts can enable **UI recomposition**
  (`enableUserInterfaceRecomposition`): HUD and scene are interpolated
  separately and composited afterwards. Slight perf/memory cost. This is
  the official version of what our composite modes approximate.
- **Tags must be nulled outside gameplay**: the guide is explicit that
  when resource validity cannot be guaranteed (loading, paused, in menus,
  video cutscenes) hosts must "set all tags to null pointers to avoid
  stability or image quality issues". HLSFG implication: flat/stale
  tagged content on intro/menu/cutscene screens is EXPECTED host
  non-compliance, not a broken tag. Never diagnose garbage hudless from
  non-gameplay phases.
- Guide also recommends DLSS-G be turned OFF (`eOff`) in fullscreen menus,
  on leaderboard-like overlays, during window/resolution changes, and
  halving motion blur magnitude while FG is on.
- Fullscreen menu detection exists (`eEnableFullscreenMenuDetection`),
  but only when UI Color and Alpha is tagged; imperfect, manual off still
  preferred.

### Buffer formats, extents, subrects (guide 5.1/5.2/10.0/11.0)

- Extent resolution or resource size of Hudless/UI buffers must exactly
  match the backbuffer.
- **Subrect**: FG can run on a rectangle of the final color buffer; the
  backbuffer tag carries only the subrect info (resource pointer may be
  NULL). Region outside the subrect is copied as-is to generated frames.
  Maps to the nvngx `DLSSG.<res>SubrectBaseX/Y/Width/Height` params.
- **Dynamic resolution**: mvec/depth extents may change per frame; the
  final color buffer (or its subrect) must stay fixed size. There is a
  fixed processing resolution (`dynamicResWidth/Height`) for mvec/depth.
- **HDR**: use R10G10B10A2 / HDR10/BT.2100. FP16 + scRGB is NOT supported
  (cost). For UI Color and Alpha, alpha channel needs precision, so
  R10G10B10A2 is not suitable FOR THE UI TAG (but is fine as
  backbuffer/hudless HDR format).
- **Bidirectional Distortion Field**: only for strong post-process
  distortion (e.g. barrel). 4ch signed, >= 8 bits per channel (R10G10B10A2
  explicitly not allowed), half-res recommended; RG = undistorted UV
  offset, BA = distorted UV offset, same scale as mvecs. When tagged,
  mvec/depth must be undistorted, FinalColor distorted, and
  Blend(Hudless, UI) = FinalColor must hold.
- Resource lifecycle: prefer `eValidUntilPresent`; `eOnlyValidNow` /
  `eValidUntilEvaluate` waste VRAM (SL copies) and are only for inputs
  reused before present. SL holds references on eValidUntilPresent
  (D3D12 only, not Vulkan).

### Modes, cadence, and presentation (guide 6.0-6.4/13.0)

- Modes: eOff / eOn (fixed multiplier) / eDynamic (dynamic MFG) / eAuto
  (legacy; fixed multiplier + auto-disable on perf loss). Turning on
  requires an explicit slDLSSGSetOptions call; loading + tagging is not
  enough.
- **`numFramesToGenerate` = N means N INTERPOLATED frames per app frame,
  i.e. N+1 presented slots** (N=1 gives 2x, not "2 generated").
- Dynamic MFG: driver >= 595.41, D3D12 only, targets display refresh or
  `dynamicTargetFrameRate`; expects the Reflex frame limiter
  (`frameLimitUs`).
- eOff frees resources by default; `eRetainResourcesWhenOff` avoids
  re-enable stutter (menu toggles should use it, plus explicit
  slFreeResources for long-term off).
- SL presents asynchronously ("SL pacer"); the host's Present() is
  non-blocking. **The real frame is always presented; an interpolated
  frame can be dropped** if it lands too close to the previous present.
  Reported FPS can exceed 2x when CPU-bound because the host's Present no
  longer blocks (~1 ms saved per frame).
- Other present-side facts: swap chain should be recreated on every
  DLSS-G on/off toggle (proxy overhead otherwise); SL owns the frame
  latency waitable object unless the app requested the flag; Reflex
  (Streamline flavor) is REQUIRED and its present markers must carry the
  same frame index as the common constants; do not set constants twice
  per frame; report/query via slDLSSGGetState (`numFramesToGenerateMax`,
  `bIsDynamicMFGSupported`, invalid state => turn off).

### Scene changes (guide 20.0)

Auto Scene Change Detection runs on every frame pair, but only when the
per-frame camera right/up/forward vectors (common constants) form an
orthonormal 3x3 matrix; otherwise ASCD is disabled entirely. HLSFG note:
nvngx/OptiScaler hosts do not give us SL constants, so we have no ASCD
equivalent and cannot rely on a reset-flag analog; treat scene-change
detection as our own responsibility if ever needed.

## Architecture map

```
src/ngx_exports.cpp   22 NVSDK exports + init/feature surface
src/plugin.cpp        OptiScaler plugin tab, ini persistence [Plugin.HLSFG]
src/backends.*        IFGBackend seam; the single LSFG instance lives here
src/lsfg_backend.*    the backend: ring buffer of source frames,
                      LSFG graph dispatch, OutputReal contract,
                      input preview, UI composite modes
src/lsfg/pipeline.cpp lsfg-vk v2.0.0-dev graph on ID3D12Device
src/lsfg/shader_bank  extraction of the 202 RT_RCDATA resources from the
                      user's Lossless.dll (runtime, never vendored)
src/ui_composite.*    one compute pass, five modes (see HUD handling)
src/mfg_state.*       settings (g_settings)
```

### Contract invariants (learned the hard way, do not regress)

- Present order is `[OutputInterpolated, OutputReal]`; OutputReal must hold
  the CURRENT real frame, otherwise every second presented slot shifts
  back in time and motion visibly oscillates.
- Group shape: one Evaluate per real frame carries the whole group.
  `DLSSG.MultiFrameIndex` / `DLSSG.MultiFrameCount` are present and read as
  1 on both hosts, through the TYPED getters (the `void*` getter fails on
  them, which is what the old "absent" note measured). With count 1 the call
  owns the group; a `count > 1` call keeps the blend fallback.
- Assumed resource states at Evaluate: backbuffer
  NON_PIXEL_SHADER_RESOURCE, hudless COPY_DEST, ring/interp UAV.
  Every transition we add must restore these exactly.
- TYPELESS inputs: views use the concrete sibling (UNORM) format; copies
  within a format family use typeless casting. Ring keeps the raw source
  family and family-mismatched sources fall back instead of risking device
  removal.
- Output name must stay `nvngx_dlssg.dll` and payloads/params use the
  `DLSSG.*` keys; the provider folder name is free (HLSFG).
- `DLSSG.MultiFrameCountMax` is the number of GENERATED frames per real
  frame (1 = 2x, 5 = 6x). MEASURED SHAPE (2026-11-28, both hosts, x3,
  `MultiFrameCount` 2):
  * `DLSSG.MultiFrameIndex` is 1 on the first call of a group and 2..N on the
    following ones; `OutputReal` is tagged **only on the index-1 call** (null
    afterwards, so the real copy happens once per group);
  * `DLSSG.OutputInterpolated` is a **plain 2D texture (DepthOrArraySize 1)**
    and the host passes the SAME resource on every call of the group - the
    index selects the PHASE, not a slice. (An earlier log printed the group
    count under a `depth=` label and made this look like an array of N
    slices; never infer the shape from that field.)
  Consequences, learned by breaking them:
  * per-slot vs whole-group must be decided by the NUMBERING
    (`MultiFrameCount > 1`), never by the resource shape - an earlier
    version read `DepthOrArraySize > 1` as "whole group in one call",
    regenerated everything on every call and advanced `fidx` twice per real
    frame, so half the pairs became (F_n, F_n): duplicated frames, read as
    judder / "earlier frames" at x3+ and double the GPU cost;
  * writing "slice = index-1" into a 2D target made the UI pass skip every
    second slot, i.e. the HUD blinked at x3+. The destination slice is
    `arraySize > 1 ? index-1 : 0` (`dstSlice`); slice-aware compositing
    (Texture2DArray SRV + CopyTextureRegion) stays for hosts that really
    hand an array;
  * a group is filled completely on its first call until an indexed call has
    been seen (`m_sawIndexedCall`), which keeps hosts that pack the group
    into one call correct.
  Per-slot rule: the call with index 1 copies the real frame into the ring
  and records the prepass, index i records only generated frame i at phase
  `i/(N+1)`, and `fidx` advances once, after index N.
  The reported ceiling is 5 (6x) because this is still a testing build
  (`ReportedMaxFrames` 1..5 caps it); 2x is the cadence that stays anchored
  and it is also what keeps Streamline from offering Dynamic MFG.
  The graph is GROW-ONLY on the count: a rebuild frees a descriptor heap and
  transients a frame still in flight references (this is what crashed a
  Dynamic MFG session), so a smaller count only rewrites the phases
  (`Pipeline::SetPhaseCount`, CPU-mapped cb) and a replaced graph is retired
  for a few evaluates instead of destroyed.
  PHASES MEASURED CORRECT (2026-11-27, tools/lsfg_pipeline_test "multi frame
  phases", 16 px/frame pan, 8 warm-up frames, gen=3): slices land at
  +4/+8/+12 px, i.e. exactly `i/(N+1)`. So the timestamp reaches the refine
  chain in shaders 257/262/266/274 and the ordering matches FlipMeter's
  presenter (`generated[0..N-1]` then the real frame). Do not "fix" the
  phases.
  The judder users actually saw at N>1 was NOT reconstruction fidelity:
  it was the composite's descriptor ring being too shallow (`kSets = 3`,
  rewritten every 1.5 groups at x3 because the composite runs once per
  GENERATED frame) plus a host slot left unwritten whenever the composite
  bailed out. FIXED 2026-11-30; user-verified in Cyberpunk 2026-12-01: x2
  through x6 all clean with the hudless tagged. `dump_analyze ring`
  (397/397 group pairs share a frame byte for byte) and `tag` (lag 0.001)
  had already excluded the ring-alias and late-tag classes, so the
  remaining suspect was timing, not content.
  A single call right after a content jump is not a valid measurement: the
  temporal channels need several frames (first frame after a change reads
  +25 px, then -0.7 px).
- A fallback group (first real frame, unsupported format, mismatched extents,
  composite skipped) fills the generated slot with the PRESENTED frame,
  never with the hudless. A hudless is half an image: hosts may keep a
  flat/stale capture tagged during intro/video phases (allowed by the guide),
  and copying it presented a white slot next to the real frame - measured as
  a white flash over the logo video at startup.
- `DLSSG.Reset` (present every call, per the measured param set and
  `Nvngx_FFX.cpp`'s `dispatchDesc.reset`) must re-prime the graph: clear
  the transients and duplicate the real frame for that group. The graph
  carries temporal state (alpha1 T=2/3, beta0 rotation 3, gamma phases);
  interpolating across a cut emits garbage groups (harness: recovered
  shift jumps from the steady -0.7 px to +25 px on the frame after a
  change).
  A re-prime can land on ANY slot: some hosts raise Reset every call, and a
  hudless tag flip lands wherever it lands. The clears and the ring copy must
  then happen anyway (clearing twice in one group is harmless) - guarding
  them on `groupStart` alone left the graph resuming from stale temporal
  state for a group whose first slot had already been presented (found by an
  external review 2026-11-30). The event is logged for the first 20
  occurrences with its slot and a `mid-group` marker, never only on the
  frame-call cadence: a host that raises Reset per call is invisible
  otherwise.
- The ring must never mix content classes. A hudless/backbuffer switch
  (host drops the tag on menus, cutscenes, loading) also re-primes; a pair
  straddling the switch interpolates "scene" against "scene + UI".
- Every generate dispatch owns its own UAV descriptor slot
  (`Pipeline::kExtUavSlots`): a descriptor is read at execution, not at
  record time, so one slot rewritten per generated frame collapses
  multi-frame output to the last slice and races frames in flight. Same
  reason `UiComposite` rotates `kSets` descriptor sets and OptiScaler's
  HudCopy keeps several heaps.
  The composite is used once per GENERATED frame, so its ring must be sized
  in groups, not in calls: `kSets = 3` was rewritten every 1.5 groups at x3
  (~78 ms at a 52 ms group), inside the host's frames in flight as soon as
  the GPU backed up - the shape of "judder appears late in a session, only
  above x2, only with the hudless composite running" (reviewed independently
  by two models 2026-11-30; now 16, and it is the first thing to suspect when
  a wrong-content slot appears at high multipliers).
- A generated slot must NEVER be left unwritten. When the composite is the
  writer (its own texture as the graph target, the host's texture as the UAV)
  every early-out - UI recomposition off, UI tag missing, extent mismatch,
  slice outside the array - has to end in `fallback(outputInterpolated)`:
  the host still presents that slot, so an untouched resource shows the
  PREVIOUS group's frame, i.e. literally an older image. `CompositeUi` and
  `UiComposite::Dispatch` return bool for exactly this reason.
- The graph is rebuilt when extent, source format or generated-frame count
  changes (all transients are sized for it); `Pipeline` is held by pointer
  for that reason.

### HUD handling, three layers (in priority order)

0. **The host's generated texture is written exactly ONCE per slot.** When the
   composition runs, the graph renders into a texture the UI pass owns and the
   composition is the only writer of `DLSSG.OutputInterpolated` (UAV, slice
   aware). The older order - graph writes the host texture, composition reads
   it and copies a composed scratch back - meant two full-frame writes per
   slot, and on a host that reuses ONE 2D target for every slot of a group the
   pacer occasionally read a slot after the next write had landed: duplicated
   frames, seen as judder that disappeared the moment "UI recomposition" was
   switched off (measured 2026-11-29). Do not reintroduce a copy into the host
   target.

1. If a host provides `DLSSG.UI`/`UIAlpha` (none measured so far on
   D3D12; OptiScaler forwards these keys only on its Vulkan path today;
   probed and logged once per session at call #5): consume for exact
   recomposition. **Implemented** as composite modes 2/3/4 in
   ui_composite (guide formula `Final.RGB = UI.RGB + (1-UI.A) *
   Hudless.RGB`):
   - `DLSSG.UIAlpha` + hudless -> mode 3: UI.RGB is recovered from the
     tagged pair as `present - (1-A)*hudless`, then
     `out = present + (1-A)*(interp - hudless)` (exact UI layer added
     on top of the interpolated hudless).
   - `DLSSG.UIAlpha` without hudless -> mode 4: approximation
     `lerp(interp, present, A)` (UI read from the single channel .r).
   - `DLSSG.UI` (Color+Alpha, premultiplied) -> mode 2:
     `out = UI.rgb + (1-UI.a) * interp`.
   UI tags must match the interpolated extent (guide 5.1); a mismatched
   tag is treated as absent and logged once, never judged. Assumed
   state for the UI resource at Evaluate: NON_PIXEL_SHADER_RESOURCE
   (same as the backbuffer; we add no transition for it).
2. Tagged hudless (trusted as delivered, see the input policy): interpolate
   the hudless ring, composite mode 0:
   `out = lerp(interp, backbuffer, mask(threshold))` - the UI pixel is
   TAKEN FROM THE REAL FRAME, never added. Adding the delta
   (`interp + (backbuffer - hudless)`, the pre-2026-11-27 form) is wrong by
   `A * (interp - hudless)`: `backbuffer - hudless` is `UI.rgb - A*hudless`
   under the guide's blending formula, so the scene's motion difference
   stays inside the UI area. Measured symptom of that bug: see-through HUD
   ghosting the world plus a strobe on every second presented slot, and
   false-positive masks sparking in noisy scene pixels. The mask is
   max-dilated over one texel so a soft delta on a UI edge cannot leave a
   half-masked ring that shimmers.
3. Untagged game: interpolate the raw backbuffer; composite mode 1
   (temporal UI mask) is **opt-in and experimental** (`TemporalUi`,
   default off) because a per-pixel threshold without temporal state
   judders in low-contrast motion. Do not turn it on by default without
   adding state/hysteresis (see backlog).

### Input preview (tab dropdown, diagnostic)

Off / HUDLess / Detected UI. HUDLess copies the tagged capture raw to both
FG outputs, bypassing the graph - this is how the healthy hudless in both
test hosts was confirmed live. Detected UI renders the composite's own
mask (mode 5: those pixels over black), i.e. the UI layer as far as this
host lets us recover it - no host tag carries the real alpha. It is the only
way to inspect that decision, because `DLSSG.UI`/`DLSSG.UIAlpha` never arrive on
D3D12 and the raw tags are therefore not previewable. Missing inputs log once
("preview: ... not provided") and the normal pipeline runs.

## Build / deploy / test loop

```powershell
# one-time, per build dir: deploy on every build instead of copying by hand
& 'C:\Program Files\CMake\bin\cmake.exe' -S . -B build -DMFG_DEPLOY_GAMES=ON
& 'C:\Program Files\CMake\bin\cmake.exe' --build 'C:\Users\knosu\OneDrive\Documents\HLSFG\build' --config Release --target mfg-provider
```

- `MFG_DEPLOY_GAMES` (default OFF, so CI and other clones are unaffected)
  adds a POST_BUILD step that copies `nvngx_dlssg.dll` into every folder of
  `MFG_DEPLOY_DIRS` that exists. `cmake/deploy_provider.cmake` reports a dll
  the running game has mapped as a warning and keeps the build green - the
  game folder then still holds the previous build, so check the hash when a
  test seems to ignore a change.
- Lossless.dll is picked up from the default Steam install roots.
- Test hosts: the **NVIDIA Streamline sample**
  (`C:/Users/knosu/Streamline_Sample/_bin`, provider folder `custom/MFG`)
  first - it starts in seconds, the donut scene always moves and there is no
  loading or cutscene to sit through, so every multi frame experiment should
  begin there. x3 is `[DLSSG] InterpolationCount=2` in its OptiScaler.ini
  (1 = 2x, up to 6). Then Cyberpunk 2077 (D:\SteamLibrary) and Control for
  real-host validation; FG on through the game's own DLSS option.
  `tools/run-x3-phases.ps1` automates the sample cycle end to end (patch the
  ini, arm the dump, run, restore, analyse). The sample MUST be capped:
  uncapped it renders thousands of fps, the pair displacement collapses and
  every phase looks correct while nothing about multi frame is exercised.
  The script defaults to `-FpsCap 60 -height 1440 -maxFrames 600`, i.e.
  ~20 real fps at x3 (50 ms per group), which is the case that shows real
  artefacts; the group interval it logs IS the host frame time, so the script
  prints a "cap check" and shouts when the run was too fast to prove
  anything. The cap MUST come from OptiScaler's
  `[Framerate] FramerateLimit`: the sample's own `-Reflex_fpsCap` is
  overridden, because OptiScaler sets the Reflex options itself for FG
  (measured 2026-11-29: requested 60, actual ~63 real fps).
  Compare x2 (`-InterpolationCount 1`) and x3 at the SAME cap. Note the
  sample has no HUD, so the UI path is only exercised in the games.
  For a game host the ORDER is fixed: run the script FIRST, start the game
  after it armed (it then waits for the captures while the game is played,
  keeping the game open). OptiScaler reads its ini at startup, so a running
  host keeps whatever multiplier it already had - the dump still arms,
  because the provider polls `mfg-dump.txt` whenever no budget is live, and
  the same poll re-arms on a rewritten file (so a wasted budget never needs a
  game restart). `-ManualArm` defers arming until Enter, i.e. until the game
  is really in gameplay, and the provider refunds static pairs, so a boot
  phase cannot consume the run. Keep the game focused during the captures -
  alt-tabbing freezes the camera (static pairs prove nothing) and a throttled
  host can gap the evaluates, which triggers the >500 ms stall re-prime and
  fakes duplicated pairs. The analysis prints the multiplier measured from
  `index.txt`, which is the only ground truth that the intended x-factor was
  actually live.
- Logs land next to the dll (`hlsfg.log`). Lines prefixed `lsfg: stage=`
  order the per-evaluate pipeline.
- Frame dumps: `custom/HLSFG/dlssg/mfg-dump.txt` with content
  `<count> <dir>` enables ROI readback dumps for offline forensics; a line of
  the form `key=value` is a setting (`motion=0.75`, `roi=w,h,x,y`,
  `every=N`), unknown keys are ignored. `every=N` captures one group in N, so
  a budget spreads over a session many minutes long - the only way to catch an
  artefact that shows up late instead of in the first 20 s. Files are named by
  a per-capture SERIAL and `index.txt`
  records `<serial> <fidx> <slot> <count> <hasReal> [<class>] [<tick ms>]`
  (class 1 = hudless source, 2 = backbuffer; class and tick absent in dumps
  older than 2026-11-30; `phases` prints 5 s time bins from the tick, so a
  burst of wrong slots is visible as consecutive bad bins):
  a per-slot group
  performs one capture per generated frame with the same fidx, so fidx-named
  files overwrote each other and x3 could never be analysed. `OutputReal` is
  optional in a capture (tagged only on index 1).
  Two hard-won properties (2026-11-30, a whole Cyberpunk run was wasted):
  * the budget counts only USABLE captures. A pair whose two ring sources are
    (nearly) identical carries no displacement, so it is dropped at drain time
    and REFUNDED - otherwise boot logos, loading screens and menus eat the
    whole budget before the game loads. `motion=` is the mean absolute byte
    delta between the two sources (0.0 for an identical pair); this is
    capture-side filtering only and must never influence rendering.
  * the config is re-read when its mtime changes, so rewriting it re-arms a
    fresh budget mid-session and deleting it disarms; serials continue from
    `index.txt` so a re-arm cannot overwrite earlier captures. Polling costs
    one stat per ~30 evaluates and only happens while no budget is live. An
    arm from the `MFG_DUMP` environment variable stays one-shot.
  `dump_analyze <dir> phases` then checks every generated slot against
  `slot/(count+1)` and prints a verdict - it is the only objective way to
  tell "the provider fills the slots wrongly" from "the provider is right and
  the presenter paces badly". `dump_analyze <dir> ring` answers a third:
  consecutive groups must share a frame byte for byte (srcold of group N is
  srcnew of group N-1), which is the cheapest test for an overwritten ring
  slot or a non-consecutive host sequence - measured 397/397 shared in a
  Cyberpunk hudless run, so that class is excluded there.
  `dump_analyze <dir> tag` answers a second,
  independent question: on the index-1 call the ring's NEWEST source is
  copied from the same instant as `OutputReal`, so `shift(real -> srcnew)`
  must be ~0; when it equals the pair displacement instead, the tagged
  hudless is one frame LATE and interpolating it judders by construction.
  That test needs no judder window - a lagging tag lags in every frame - and
  the verdict refuses to conclude anything when no capture carried a hudless
  source. `tools/run-x3-phases.ps1` automates the whole
  cycle (arm, wait for captures, analyse) and prints both verdicts. Remove
  `mfg-dump.txt` for clean smoke tests.

## Conventions

- Log actionable facts through MFG_LOG_INFO with stable prefixes; per frame
  logs only at calls <= 3 or >= 500 spacing.
- New settings: atomic in mfg_state.h, persisted in plugin.cpp
  ([Plugin.HLSFG] ini), a tab control only when a user decision is real
  (not for internal debug knobs).
- No game names in shader/code comments as tuning justification: describe
  the measured host *behavior* class instead ("static flat tag", "frozen
  frame"), the game belongs in AGENTS/README observations.
- CRLF, no tabs in new code, comments explain *why* (measured behavior or
  contract), not what.

## Backlog (priority order)

1. **Temporal UI mask with state**: ping-pong mask texture + hysteresis
   (findings stay pinned until they really move), optionally gated by
   global camera motion from the flow field. Mode 0 now replaces the UI
   pixel instead of adding a delta, so a stateless hudless mask no longer
   strobes; state is what stops *moving* UI (counters, markers, animated
   bars) from stepping at the real-frame rate against an interpolated
   world. Untagged hosts still need the opt-in temporal mask hardened this
   way before it can become a default.
2. **"Performance" shader family** (requested 2026-11-27, the desktop LS
   quality/performance switch). Lossless.dll ships every graph shader twice:
   `resource id = 49 + shaderId + (perf ? 23 : 0) + (fp16 ? 0 : 49)`
   (lsfg-vk `shader_registry.cpp`), so the perf set sits 23 slots after the
   quality set our bank reflects. It is NOT a drop-in swap: the topology
   differs and the SRV/UAV counts prove it - alpha0 alpha1 use one temporal
   image instead of two (`m = perf ? 1 : 2`), beta0 takes 6 SRVs instead of
   12, gamma0 5 instead of 9, the gamma1/delta1 temps are halved (259: 3/2
   instead of 3/4, 262: 4/1 instead of 6/1, 271-274 likewise). So the work is
   (a) load and reflect the perf blobs in `shader_bank`, (b) parameterize
   `Pipeline`'s channel structs by the family (temporals, temp counts, SRV
   order), (c) a tab toggle that rebuilds the graph (grow-only rebuild path
   already exists). Expect roughly half the flow/temporal cost, softer thin
   detail in motion.
3. **Subrect support** (`*SubrectBaseX/Y/Width/Height`): copy regions
   instead of whole frames where the host presents via subrects.
4. **R10G10B10A2 + HDR** color path audit (PQ10 profiles) and the
   BidirectionalDistortionField / NoWarp inputs.
5. Vulkan surface (later; MAKO FG behind the same seam).

## Housekeeping

- CI builds the dll and dumps the export table (22 NVSDK exports +
  OptiPluginInit) - keep that green.
- Push: `git -c credential.helper='!gh auth git-credential' push` (gh
  auth on the dev machine). Repo: github.com/knosuhor/HLSFG.
- Do not commit anything NVIDIA/LS proprietary; shaders extract at runtime.
- `_staging/` is scratch (ignored); keep diagnostic outputs there, not in
  the repo.
