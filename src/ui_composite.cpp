// UI recomposition (hudless path), see ui_composite.h for the contract.
#include "ui_composite.h"

#include "log.h"

#include <cstring>

namespace mfg
{
namespace
{
const char* const kShader = R"(Texture2D<float4> Hudless : register(t0);
Texture2D<float4> Present : register(t1);
Texture2D<float4> Interp : register(t2);
Texture2D<float4> Ui : register(t3);
RWTexture2D<float4> Dst : register(u0);
cbuffer Params : register(b0) { uint W; uint H; float Cutoff; uint Mode; };

// |present - hudless| at a clamped neighbour: the only signal available
// without a tagged UI layer. Non-zero exactly where the host drew UI on
// top of the hudless capture.
float DeltaAt(int2 p, int2 lim)
{
    p = clamp(p, int2(0, 0), lim);
    float3 d = abs(Hudless.Load(int3(p, 0)).rgb - Present.Load(int3(p, 0)).rgb);
    return max(d.r, max(d.g, d.b));
}

[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const int2 p = int2(id.x, id.y);
    const int2 lim = int2(W - 1, H - 1);
    float3 hcol = Hudless.Load(int3(p, 0)).rgb;
    float3 pcol = Present.Load(int3(p, 0)).rgb;
    float3 d = abs(hcol - pcol);
    float delta = max(d.r, max(d.g, d.b));
    // 0.008 ~= 2/255: anything below one 8-bit texel of difference is noise
    // (dithering, the host's own hudless copy), not UI.
    float t = max(Cutoff, 0.008);
    float mask;
    float4 it = Interp.Load(int3(p, 0));

    // UI coverage, max-dilated over one texel so a soft/partial delta on a UI
    // edge cannot leave a half-masked ring that shimmers. Only the modes that
    // act on the delta pay for the 9 taps.
    float m = 0.0;
    if (Mode == 0 || Mode == 5)
    {
        [unroll] for (int dy = -1; dy <= 1; ++dy)
            [unroll] for (int dx = -1; dx <= 1; ++dx)
                m = max(m, smoothstep(t, t * 2.0, DeltaAt(p + int2(dx, dy), lim)));
    }

    if (Mode == 5)
    {
        // "Detected UI" preview: the pixels the composite takes from the real
        // frame, everything else black. This is the closest thing to a UI
        // layer the D3D12 path can show - the host never delivers a UI
        // Color+Alpha tag here, so the alpha itself does not exist; for an
        // opaque element this is exactly its colour, for a translucent one it
        // is the pixel the guide's blending formula would place over the
        // hudless anyway.
        Dst[p] = float4(pcol * m, 1.0);
    }
    else if (Mode == 0)
    {
        // hudless delta. (present - hudless) is NOT an additive UI layer:
        // with the guide's blending formula it equals UI.rgb - A * hudless,
        // so adding it to the interpolated frame leaves A * (interp -
        // hudless) behind, i.e. the scene's motion difference inside the UI
        // area. Alternating presented slots then strobe the HUD and the
        // world bleeds through it. Where UI exists the pixel must come from
        // the real frame instead: replace, never add.
        Dst[p] = float4(lerp(it.rgb, pcol, m), it.a);
    }
    else if (Mode == 2)
    {
        // UI Color and Alpha (guide formula, UI.RGB premultiplied):
        //   Final.RGB = UI.RGB + (1 - UI.A) * Hudless.RGB
        // with the interpolated frame in the hudless role.
        float4 ui = Ui.Load(int3(id.xy, 0));
        Dst[id.xy] = float4(ui.rgb + (1.0 - ui.a) * it.rgb, it.a);
    }
    else if (Mode == 3)
    {
        // UI Alpha, exact (hudless available): the guide formula gives
        //   UI.RGB = present - (1 - A) * hudless
        // so   out = UI.RGB + (1 - A) * interp
        //        = present + (1 - A) * (interp - hudless)
        float a = Ui.Load(int3(id.xy, 0)).r;
        Dst[id.xy] = float4(pcol + (1.0 - a) * (it.rgb - hcol), it.a);
    }
    else if (Mode == 4)
    {
        // UI Alpha without hudless (approximation): the alpha marks UI
        // pixels; take them sharp from the current real frame.
        float a = Ui.Load(int3(id.xy, 0)).r;
        Dst[id.xy] = float4(it.rgb + (pcol - it.rgb) * a, it.a);
    }
    else
    {
        // temporal: reference is the previous backbuffer; pixels that
        // did not change between real frames are UI or static content.
        // The threshold is RELATIVE to the pixel's own luminance
        // (motion perception is contrast-scaled, not absolute: an
        // absolute floor over-masks dark scenes and visually disables
        // frame gen, a bright-only gate is single-game tuning). A
        // pixel counts as unchanged when its delta stays below
        // max(0.5*Cutoff, 25% of its own luma), so flat low-contrast
        // areas mask (indistinguishable from their interpolation)
        // while real detail motion stays interpolated.
        float lp = max(pcol.r, max(pcol.g, pcol.b));
        float lr = max(hcol.r, max(hcol.g, hcol.b));
        float l = max(lp, lr);
        float thr = max(t * 0.5, 0.25 * l);        mask = 1.0 - smoothstep(thr, thr * 2.0, delta);
        Dst[id.xy] = float4(it.rgb + (pcol - it.rgb) * mask, it.a);
    }
})";
DXGI_FORMAT Concrete(DXGI_FORMAT f)
{
    // Typeless resources need a concrete view format.
    switch (f)
    {
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    default:
        return f;
    }
}

D3D12_RESOURCE_BARRIER Trans(ID3D12Resource* res,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}
} // namespace

bool UiComposite::Init(ID3D12Device* device)
{
    if (m_ready)
        return true;
    if (device == nullptr)
        return false;
    m_device = device;
    m_heapInc = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    HMODULE lib = LoadLibraryA("d3dcompiler_47.dll");
    if (lib == nullptr)
    {
        MFG_LOG_ERROR("ui: d3dcompiler_47.dll not found");
        return false;
    }
    using PFN_D3DCOMPILE = HRESULT(WINAPI*)(LPCVOID, UINT, LPCSTR,
        const void*, void*, LPCSTR, LPCSTR, UINT,
        UINT, ID3DBlob**, ID3DBlob**);
    const auto compile = reinterpret_cast<PFN_D3DCOMPILE>(
        GetProcAddress(lib, "D3DCompile"));
    if (compile == nullptr)
    {
        MFG_LOG_ERROR("ui: D3DCompile not available");
        return false;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> errs;
    const HRESULT hr = compile(kShader, (UINT) std::strlen(kShader),
        nullptr, nullptr, nullptr, "CSMain", "cs_5_1", 0, 0,
        &code, &errs);
    if (FAILED(hr))
    {
        MFG_LOG_ERROR("ui: shader compile failed hr=0x%lx %s",
            (unsigned long) hr,
            errs != nullptr ? (const char*) errs->GetBufferPointer()
                           : "");
        return false;
    }

    // root signature: constants(w, h, cutoff, mode) | SRV table(4) | UAV(1)
    D3D12_DESCRIPTOR_RANGE srv{}, uav{};
    srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.NumDescriptors = 4;
    srv.BaseShaderRegister = 0;
    srv.OffsetInDescriptorsFromTableStart = 0;
    uav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.NumDescriptors = 1;
    uav.BaseShaderRegister = 0;
    uav.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[0].Constants.ShaderRegister = 0;
    rp[0].Constants.RegisterSpace = 0;
    rp[0].Constants.Num32BitValues = 4;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].DescriptorTable.NumDescriptorRanges = 1;
    rp[1].DescriptorTable.pDescriptorRanges = &srv;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[2].DescriptorTable.NumDescriptorRanges = 1;
    rp[2].DescriptorTable.pDescriptorRanges = &uav;

    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 3;
    rs.pParameters = rp;
    Microsoft::WRL::ComPtr<ID3DBlob> rsBlob;
    if (FAILED(D3D12SerializeRootSignature(&rs,
            D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr)))
    {
        MFG_LOG_ERROR("ui: root signature serialize failed");
        return false;
    }
    if (FAILED(device->CreateRootSignature(0,
            rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
            IID_PPV_ARGS(&m_root))))
    {
        MFG_LOG_ERROR("ui: root signature create failed");        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC ps{};
    ps.pRootSignature = m_root.Get();
    ps.CS.pShaderBytecode = code->GetBufferPointer();
    ps.CS.BytecodeLength = code->GetBufferSize();
    if (FAILED(device->CreateComputePipelineState(&ps, IID_PPV_ARGS(&m_pso))))
    {
        MFG_LOG_ERROR("ui: pipeline state create failed");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    // 4 SRV + 1 UAV per set, kSets sets rotating per dispatch: rewriting
    // the descriptors of a set the GPU may still be executing would make
    // the pass sample a different frame's textures (visible as an
    // alternating duplicate), so each frame in flight gets its own set.
    hd.NumDescriptors = 5 * kSets;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_heap))))
    {
        MFG_LOG_ERROR("ui: descriptor heap create failed");
        return false;
    }

    m_ready = true;
    MFG_LOG_INFO("ui: composite pass ready");
    return true;
}
ID3D12Resource* UiComposite::PrepareSource(
    const D3D12_RESOURCE_DESC& interpDesc)
{
    if (!m_ready || !EnsureScratch(interpDesc))
        return nullptr;
    return m_scratch.Get();
}

bool UiComposite::EnsureScratch(const D3D12_RESOURCE_DESC& interpDesc)
{
    if (m_scratch != nullptr && m_scratchW == interpDesc.Width &&
        m_scratchH == interpDesc.Height &&
        m_scratchFmt == interpDesc.Format)
        return true;
    m_scratch.Reset();
    m_scratchW = interpDesc.Width;
    m_scratchH = interpDesc.Height;
    m_scratchFmt = interpDesc.Format;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = interpDesc;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // The scratch is one image: the array slicing happens in the SRV and in
    // the copy into the host's slice.
    rd.DepthOrArraySize = 1;
    if (FAILED(m_device->CreateCommittedResource(&hp,
            D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            IID_PPV_ARGS(&m_scratch))))
    {
        m_scratchW = 0;
        MFG_LOG_ERROR("ui: scratch alloc failed (%ux%u fmt %u)",
            (unsigned) interpDesc.Width,
            (unsigned) interpDesc.Height,
            (unsigned) interpDesc.Format);
        return false;
    }
    return true;
}
bool UiComposite::Dispatch(ID3D12GraphicsCommandList* cmd,
    ID3D12Resource* hudless, ID3D12Resource* present,
    ID3D12Resource* src, ID3D12Resource* ui, uint32_t width,
    uint32_t height, float cutoff, uint32_t mode,
    D3D12_RESOURCE_STATES hudlessState, ID3D12Resource* dst,
    uint32_t dstSlice)
{
    if (!m_ready || cmd == nullptr || hudless == nullptr ||
        present == nullptr || src == nullptr || dst == nullptr ||
        width == 0 || height == 0)
        return false;
    // modes 2..4 read the UI texture (t3); the others ignore it
    if (ui == nullptr && mode >= 2 && mode <= 4)
        return false;
    const D3D12_RESOURCE_DESC dstDesc = dst->GetDesc();
    if (dstSlice >= dstDesc.DepthOrArraySize)
    {
        if (!m_warned)
        {
            m_warned = true;
            MFG_LOG_INFO("ui: slice %u outside the output array of %u, "
                "composite skipped", dstSlice,
                (unsigned) dstDesc.DepthOrArraySize);
        }
        return false;
    }

    // heap: [base+0] hudless [base+1] present [base+2] generated source
    // [base+3] ui [base+4] output UAV, base rotating over kSets
    // (modes without a UI texture bind the hudless slot as a placeholder;
    // the shader does not read t3 in those modes)
    const auto cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
    const auto gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
    const UINT base = (m_set++ % kSets) * 5u;
    ID3D12Resource* sr[4] = {hudless, present, src,
        ui != nullptr ? ui : hudless};
    for (UINT i = 0; i < 4; ++i)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = Concrete(sr[i]->GetDesc().Format);
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        sv.Shader4ComponentMapping =
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        m_device->CreateShaderResourceView(sr[i], &sv,
            {cpu.ptr + m_heapInc * (base + i)});
    }
    // The output is written straight from the dispatch: no scratch copy, so
    // the host's texture is written exactly once per generated frame.
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = Concrete(dstDesc.Format);
    if (dstDesc.DepthOrArraySize > 1)
    {
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uv.Texture2DArray.FirstArraySlice = dstSlice;
        uv.Texture2DArray.ArraySize = 1;
        uv.Texture2DArray.MipSlice = 0;
    }
    else
    {
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    }
    m_device->CreateUnorderedAccessView(dst, nullptr, &uv,
        {cpu.ptr + m_heapInc * (base + 4)});

    const D3D12_RESOURCE_STATES npsr =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // The UI texture is assumed to arrive in NON_PIXEL_SHADER_RESOURCE
    // (like the backbuffer), so sampling needs no transition at all.
    const D3D12_RESOURCE_BARRIER pre[] = {
        Trans(src, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, npsr),
        Trans(hudless, hudlessState, npsr),
    };
    cmd->ResourceBarrier(2, pre);

    struct Cb { uint32_t w, h; float cutoff; uint32_t mode; };
    const Cb cb{width, height, cutoff, mode};
    ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(m_root.Get());
    cmd->SetComputeRoot32BitConstants(0, 4, &cb, 0);
    cmd->SetComputeRootDescriptorTable(1, {gpu.ptr + (uint64_t) m_heapInc * base});
    cmd->SetComputeRootDescriptorTable(2,
        {gpu.ptr + (uint64_t) m_heapInc * (base + 4)});
    cmd->SetPipelineState(m_pso.Get());
    cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);

    // No copy back: the dispatch above wrote the host's texture directly, so
    // it must only be handed back in the state the host expects, together with
    // the sampled source and the hudless.
    const D3D12_RESOURCE_BARRIER post[] = {
        Trans(src, npsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        Trans(hudless, npsr, hudlessState),
    };
    cmd->ResourceBarrier(2, post);
    return true;
}

void UiComposite::Release()
{
    m_scratch.Reset();
    m_heap.Reset();
    m_pso.Reset();
    m_root.Reset();
    m_device.Reset();
    m_ready = false;
    m_warned = false;
    m_set = 0;
    m_scratchW = 0;
    m_scratchH = 0;
    m_scratchFmt = DXGI_FORMAT_UNKNOWN;
}
} // namespace mfg
