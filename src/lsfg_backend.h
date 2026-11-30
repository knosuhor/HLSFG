// LSFG backend: frame generation on the HUD-less frame pair.
//
// The LS 3.2.1 native blob (Lossless.dll, 202 RCDATA resources) yields
// the DXBC compute family ids 255-279; the lsfg-vk v2.0.0-dev graph
// provides the schedule semantics. The backend runs that graph directly
// on the caller's D3D12 device, no Vulkan interop (docs/PHASE1.md).
#pragma once

#include "backends.h"

#include "ui_composite.h"
#include "lsfg/pipeline.h"
#include "lsfg/shader_bank.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace mfg
{
class LsfgBackend final : public IFGBackend
{
  public:
    const char* Name() const override { return "LSFG"; }
    NVSDK_NGX_Result InitD3D12(ID3D12Device* device) override;
    NVSDK_NGX_Result EvaluateD3D12(ID3D12GraphicsCommandList* cmdList,
                                   NVSDK_NGX_Parameter* params) override;
    void Shutdown() override;

  private:
    bool EnsurePipeline(uint32_t width, uint32_t height, uint32_t slices,
        DXGI_FORMAT sourceFormat);

    ID3D12Device* m_device = nullptr;
    lsfg::ShaderBank m_bank;
    // Held by pointer so a resolution / format / slice-count change can
    // rebuild the whole graph (every transient is sized for the extent; a
    // stale graph would CopyResource mismatched dimensions).
    std::unique_ptr<lsfg::Pipeline> m_pipeline =
        std::make_unique<lsfg::Pipeline>();
    std::vector<std::unique_ptr<lsfg::Pipeline>> m_retired;
    uint32_t m_pipelineW = 0;
    uint32_t m_pipelineH = 0;
    uint32_t m_pipelineSlices = 0;
    uint32_t m_pipelineFlow = 0;
    DXGI_FORMAT m_pipelineFormat = DXGI_FORMAT_UNKNOWN;
    bool m_bankReady = false;      // shaders extracted + reflected
    bool m_pipelineReady = false;  // graph built for this resolution
    bool m_pipelineFailed = false; // do not retry this session
    bool m_formatWarned = false;
    bool m_extentWarned = false;   // interp/source extent mismatch logged
    bool m_rgb10Logged = false;   // R10G10B10A2 acceptance logged once
    uint64_t m_fidx = 0;           // real frames fed into the ring
    uint64_t m_calls = 0;
    uint64_t m_generations = 0;
    uint64_t m_fallbacks = 0;
    uint64_t m_resets = 0;         // DLSSG.Reset / source-class re-primes
    uint64_t m_lastCallMs = 0;     // GetTickCount64 of the previous evaluate
    // Content class of the ring (1 = hudless, 2 = backbuffer, 0 = unknown).
    // A ring must never mix classes: interpolating a hudless frame against a
    // with-UI frame doubles/smears the UI for one group.
    uint32_t m_contentClass = 0;
    UiComposite m_ui;             // hudless UI recomposition pass
    bool m_uiFailed = false;      // do not retry this session

    // Compiles the UI pass on first use; false when it cannot run.
    bool EnsureUiPass();

    // Moves the current graph aside instead of destroying it: a rebuild frees
    // a descriptor heap and transients that a command list still in flight may
    // reference (device removal). Retired graphs are dropped a few evaluates
    // later, by when the GPU has finished them.
    void RetirePipeline();

    // Composes the UI from the graph's output (src) straight into the host's
    // generated target (dst, slice dstSlice): when this runs it is the ONLY
    // writer of that target, so the frame is written once per slot. Returns
    // false when nothing was recorded into dst - the caller MUST then write
    // the slot itself, because a host slot left untouched is presented as the
    // previous group's content (measured 2026-11-30: literally an older frame).
    bool CompositeUi(ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* ringSlot, ID3D12Resource* backbuffer,
        ID3D12Resource* src, ID3D12Resource* dst,
        const D3D12_RESOURCE_DESC& interpDesc, uint32_t mode,
        ID3D12Resource* uiTex, uint32_t dstSlice);

    bool m_temporalLogged = false;  // first temporal composite logged
    bool m_previewLogged = false;   // input preview active logged
    int m_previewAbsentLogged = 0;  // bit 1: hudless absent log once,
                                   // bit 2: uiAlpha, bit 4: ui
    bool m_uiTagLogged = false;     // UI-tag composite first used
    bool m_uiMismatchLogged = false; // UI tag extent mismatch logged
    bool m_realMismatchLogged = false; // OutputReal format mismatch logged
    bool m_perslotLogged = false;      // per-slot multi frame first seen
    // True once the host has actually called a group's index > 1, i.e. it
    // names the slice it wants. Until then a group is filled completely on its
    // first call, which keeps whole-group-in-one-call hosts correct.
    bool m_sawIndexedCall = false;
    // whole-group call with several slices: UI recomposition is skipped for
    // that shape (no measured host does it), logged once
    bool m_wholeGroupUiLogged = false;
    // Group completeness in per-slot mode: how many groups the host asked for
    // and how many it asked for only partially (a dropped interpolated slot).
    uint32_t m_groupSlots = 0;
    uint32_t m_groupTarget = 0;
    uint64_t m_groups = 0;
    uint64_t m_shortGroups = 0;
    uint64_t m_groupStartMs = 0;   // GetTickCount64 when the group started
    uint32_t m_groupDtSum = 0;     // summed group interval, ms
    uint32_t m_groupDtMax = 0;     // worst group interval, ms
};
} // namespace mfg
