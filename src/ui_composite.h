// UI recomposition pass: generated frames get the UI contribution
// layered on top of the interpolated world so HUD and menu elements
// never warp or strobe. Modes (Streamline ProgrammingGuideDLSS_G 5.1):
//   mode 0 (hudless delta): the UI layer is (present - hudless),
//     masked by smoothstep(cutoff), out = interp + ui.
//   mode 1 (temporal, untagged host, opt-in): reference is the
//     previous backbuffer; pixels that did not change between real
//     frames are UI (or static content), so
//     mask = 1 - smoothstep(cutoff, 2*cutoff, |present - prev|),
//     out = lerp(interp, present, mask).
//   mode 2 (UI Color and Alpha, SL kBufferTypeUIColorAndAlpha /
//     DLSSG.UI): guide blending formula with interp in the hudless
//     role, out = UI.RGB + (1 - UI.A) * interp (UI.RGB premultiplied).
//   mode 3 (UI Alpha, SL kBufferTypeUIAlpha / DLSSG.UIAlpha, exact
//     when hudless is available): the guide formula recovers
//     UI.RGB = present - (1 - A) * hudless, so
//     out = present + (1 - A) * (interp - hudless).
//   mode 4 (UI Alpha without hudless, approximation): the alpha marks
//     UI pixels; take them sharp from the current real frame,
//     out = lerp(interp, present, A).
// UIAlpha is a single-channel buffer per the guide; the shader reads
// its first channel.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>

namespace mfg
{
class UiComposite
{
  public:
    // Compiles the compute shader and builds the root signature / PSO.
    // Returns false on any failure (caller disables compositing).
    bool Init(ID3D12Device* device);
    bool Ready() const { return m_ready; }

    // A texture of the generated frame's size/format, owned by this pass and
    // used as the graph's GENERATE target when the composition runs: the host's
    // texture is then written exactly once per generated frame, by the
    // composition itself (UAV), instead of being written by the graph and then
    // copied over. That second full-frame write per slot is what made the
    // pacer occasionally read a slot after the next one had overwritten it:
    // duplicated frames, seen as judder that disappeared with UI
    // recomposition off.
    ID3D12Resource* PrepareSource(const D3D12_RESOURCE_DESC& interpDesc);

    // hudless: current HUDLess frame (modes 0/3) or previous
    //   backbuffer (mode 1) in UAV state on entry (pipeline ring).
    // present: current backbuffer with UI, assumed
    //   NON_PIXEL_SHADER_RESOURCE on entry and exit.
    // src: the graph's generated frame, UNORDERED_ACCESS on entry, sampled
    //   here and left UNORDERED_ACCESS.
    // dst: the host's OutputInterpolated; written as UAV at dstSlice and left
    //   UNORDERED_ACCESS. This is the only writer of that resource.
    // ui: the UI texture (modes 2/3/4), assumed
    //   NON_PIXEL_SHADER_RESOURCE on entry and exit; unused otherwise.
    // Cutoff: percent-scale threshold, e.g. 0.02 for the default 2%.
    // hudlessState is the resource state `hudless` arrives in: UNORDERED_ACCESS
    // for the ring slot in the normal pipeline, COPY_DEST for the raw tagged
    // capture (the input-preview path reads it straight from the host).
    // Returns true only when the dispatch was recorded into dst; a false
    // return means the caller still owns the write of that slot.
    bool Dispatch(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hudless,
        ID3D12Resource* present, ID3D12Resource* src,
        ID3D12Resource* ui, uint32_t width, uint32_t height,
        float cutoff, uint32_t mode,
        D3D12_RESOURCE_STATES hudlessState,
        ID3D12Resource* dst, uint32_t dstSlice = 0);

    void Release();

  private:
    bool EnsureScratch(const D3D12_RESOURCE_DESC& interpDesc);

    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_heap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_scratch;
    // Descriptor sets rotate per dispatch so a set still referenced by an
    // in-flight command list is never rewritten (same reason OptiScaler's
    // HudCopy keeps HudCopy_NUM_OF_HEAPS heaps). A descriptor is read at
    // EXECUTION, not at record time, and this pass is used once per GENERATED
    // FRAME: at x3 that is 2 dispatches per group, so kSets = 3 rewrote a set
    // after 1.5 groups (~78 ms at a 52 ms group) - inside the host's frames in
    // flight once the GPU backed up, which is what makes the corruption appear
    // late in a session and only at multipliers above x2 (measured 2026-11-30,
    // see AGENTS). Keep this at least as deep as the host can queue.
    static constexpr UINT kSets = 16;
    UINT m_set = 0;
    UINT m_heapInc = 0;
    uint64_t m_scratchW = 0;
    uint64_t m_scratchH = 0;
    DXGI_FORMAT m_scratchFmt = DXGI_FORMAT_UNKNOWN;
    bool m_ready = false;
    bool m_warned = false;
};
} // namespace mfg

