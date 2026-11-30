#include "lsfg_backend.h"

#include "log.h"
#include "mfg_state.h"

#include "lsfg/dll_extract.h"

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace mfg
{
namespace
{
// Lossless.dll lookup order: explicit override first, then the two
// Steam install roots (measured default install locations).
const char* const kDllCandidates[] = {
    "C:/Program Files (x86)/Steam/steamapps/common/Lossless Scaling/Lossless.dll",
    "C:/Program Files/Steam/steamapps/common/Lossless Scaling/Lossless.dll",
};

// Game root next to OptiScaler.dll: our module lives in
// <root>/custom/<name>/dlssg/nvngx_dlssg.dll, so four parent_path()
// hops reach the root. Sanity-checked by OptiScaler.ini next to it
// so test harnesses and odd layouts never make a bogus candidate.
std::filesystem::path GameRootFromModule()
{
    wchar_t modPath[MAX_PATH] = {};
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR) &GameRootFromModule, &mod) == 0 ||
        mod == nullptr || GetModuleFileNameW(mod, modPath, MAX_PATH) == 0)
        return {};
    const std::filesystem::path p = std::filesystem::path(modPath)
        .parent_path().parent_path().parent_path().parent_path();
    std::error_code ec;
    if (!std::filesystem::exists(p / "OptiScaler.ini", ec) || ec)
        return {};
    return p;
}

// hudless availability tracking across burst evaluates (logging only)
uint64_t g_nullStreak = 0;

bool UavStoreSupported(ID3D12Device* device, DXGI_FORMAT fmt)
{
    if (device == nullptr)
        return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
    fs.Format = fmt;
    if (device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs,
            sizeof(fs)) != S_OK)
        return false;
    return (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

// Concrete view format for a (possibly TYPELESS) resource: SRV and UAV
// descriptors reject TYPELESS formats, so views must use the fully typed
// sibling (games commonly tag their hudless as R8G8B8A8_TYPELESS).
DXGI_FORMAT ConcreteFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fmt;
    }
}

// Family base of a format: members of one family share the byte layout,
// so CopyResource between them (and between a TYPELESS resource and its
// typed sibling) is a valid typeless cast.
DXGI_FORMAT FamilyFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    default:
        return fmt;
    }
}

bool SameFamily(DXGI_FORMAT a, DXGI_FORMAT b)
{
    return FamilyFormat(a) == FamilyFormat(b);
}

// Formats the LS graph can consume directly. The shaders sample and
// store [0,1] floats, so the whole 8-bit UNORM family works, including
// its TYPELESS variants (viewed as the typed sibling); R10G10B10A2
// (10-bit backbuffers, e.g. Control) runs the same graph when the
// device supports typed UAV stores for it.
bool IsSupportedFormat(ID3D12Device* device, DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return true;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return UavStoreSupported(device, DXGI_FORMAT_R10G10B10A2_UNORM);
    default:
        return false;
    }
}

ID3D12Resource* GetResource(NVSDK_NGX_Parameter* params, const char* key)
{
    void* resource = nullptr;
    if (params->Get(key, &resource) == NVSDK_NGX_Result_Success)
        return static_cast<ID3D12Resource*>(resource);
    return nullptr;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return barrier;
}

void CopyFrame(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* dst,
        ID3D12Resource* src, D3D12_RESOURCE_STATES srcState)
{
    const D3D12_RESOURCE_BARRIER pre[] = {
        Transition(src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_DEST),
    };
    cmdList->ResourceBarrier(2, pre);
    cmdList->CopyResource(dst, src);
    const D3D12_RESOURCE_BARRIER post[] = {
        Transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState),
        Transition(dst, D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    cmdList->ResourceBarrier(2, post);
}
// --- debug frame dump (MFG_DUMP) -------------------------------------
// Optional runtime diagnosis: every burst evaluate copies a small ROI of
// OutputReal and OutputInterpolated into readback buffers; the bytes land
// on disk a few evals later, once the copy has certainly completed. The
// files are packed rows of the source format (4 Bpp) sized per meta.txt,
// analyzed offline by tools/dump_analyze. Environment variables:
//   MFG_DUMP=<count>      dump this many burst evaluates (unset = off)
//   MFG_DUMP_DIR=<path>   output directory (default %TEMP%\mfg-framedumps)
//   MFG_DUMP_ROI=w,h,x,y  crop rectangle (default 640x360 centered)
// One in-flight capture: 0 = OutputReal (only tagged on the first call of a
// group), 1 = OutputInterpolated, 2 = ring older, 3 = ring newest. Files are
// named by a serial, not by fidx: a per-slot group performs one capture per
// generated frame with the SAME fidx, so fidx-named files overwrote each
// other and the offline analysis could only ever see the last slot.
struct DumpSlot
{
    Microsoft::WRL::ComPtr<ID3D12Resource> rb[4];
    uint64_t serial = 0;
    uint64_t fidx = 0;
    uint32_t slot = 0;   // MultiFrameIndex of the call (1..count)
    uint32_t count = 0;  // MultiFrameCount of the group
    bool hasReal = false;
    uint32_t srcClass = 0;  // 1 = hudless source, 2 = backbuffer source
    uint64_t tick = 0;      // GetTickCount64 at capture, so a run can be
                            // aligned with the log and with what was seen
    uint64_t stamp = 0;
    size_t allocSize = 0;   // readback size THIS slot was allocated for
};

struct DumpImpl
{
    bool enabled = false;
    bool fromFile = false;      // armed from mfg-dump.txt, so it can be re-read
    bool completed = false;     // the budget ran out and was logged
    uint64_t remaining = 0;
    uint64_t stamp = 0;
    uint64_t serial = 0;   // unique per capture: two slots share one fidx
    uint64_t polls = 0;    // config polls, throttled to one per ~30 evaluates
    uint32_t every = 1;    // capture one group in N: the budget then covers a
                           // long session instead of its first seconds
    uint64_t written = 0;
    uint64_t skippedStatic = 0;
    uint32_t roiW = 0, roiH = 0, roiX = 0, roiY = 0;
    uint32_t fmt = 0;  // DXGI_FORMAT of the captured resources
    size_t pitch = 0, size = 0;
    float minMotion = 0.0f;     // below this a pair carries no displacement
    long long cfgStamp = -1;    // mtime of the config we consumed
    std::wstring cfgPath;       // <dll>\mfg-dump.txt, resolved once
    std::wstring dir;
    DumpSlot pool[12];
    size_t cursor = 0;
} g_dump;

// A pair with no displacement carries no phase information. Boot logos,
// loading screens, menus and a flat/stale host tag are static, and the old
// budget was spent on exactly those: measured 2026-11-30, a whole run found
// nothing because the captures were taken before the game had loaded.
// This is capture-side filtering only - it must never influence rendering.
constexpr float kDumpMinMotion = 0.75f;  // mean |delta| per colour byte, 0..255

// <dll>\mfg-dump.txt, resolved once. A file survives every launch path
// (Steam relaunches, launcher wrappers) where a custom env var does not.
std::wstring DumpConfigPath()
{
    wchar_t modPath[MAX_PATH] = {};
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR) &DumpConfigPath, &mod) && mod != nullptr &&
        GetModuleFileNameW(mod, modPath, MAX_PATH) > 0)
    {
        return (std::filesystem::path(modPath).parent_path() /
            L"mfg-dump.txt").wstring();
    }
    return std::wstring();
}

void DumpDisarm(const char* why)
{
    if (!g_dump.enabled)
        return;
    g_dump.enabled = false;
    g_dump.remaining = 0;
    MFG_LOG_INFO("lsfg: dump disarmed (%s): %llu written, %llu static skipped",
        why, (unsigned long long) g_dump.written,
        (unsigned long long) g_dump.skippedStatic);
}

// Parses the config and arms a capture budget. `fromFile` forces the file:
// on a re-arm MFG_DUMP already holds the previous count and would otherwise
// win over the new one. Positional lines are <count>, <dir>, <roi>; anything
// of the form key=value is a setting (motion=, roi=), unknown keys ignored.
void DumpSetup(ID3D12Device* device, uint32_t imgW, uint32_t imgH,
    bool fromFile)
{
    (void) device;
    char buf[64] = {};
    bool useFile = fromFile;
    float motion = kDumpMinMotion;
    std::string motionText, everyText;   // key=value settings from the file
    if (!useFile && GetEnvironmentVariableA("MFG_DUMP", buf, sizeof(buf)) == 0)
        useFile = true;
    if (useFile)
    {
        if (g_dump.cfgPath.empty())
            g_dump.cfgPath = DumpConfigPath();
        if (g_dump.cfgPath.empty())
            return;
        FILE* f = _wfopen(g_dump.cfgPath.c_str(), L"r");
        if (f == nullptr)
            return;
        char lbuf[256] = {};
        std::string cnt, dir, roi;
        while (std::fgets(lbuf, sizeof(lbuf), f) != nullptr)
        {
            std::string line = lbuf;
            while (!line.empty() && (line.back() == '\n' ||
                    line.back() == '\r' || line.back() == ' ' ||
                    line.back() == '\t'))
                line.pop_back();
            if (line.empty())
                continue;
            const size_t eq = line.find('=');
            if (eq != std::string::npos)
            {
                const std::string key = line.substr(0, eq);
                const std::string val = line.substr(eq + 1);
                if (key == "motion")
                    motionText = val;
                else if (key == "every")
                    everyText = val;
                else if (key == "roi")
                    roi = val;
                continue;   // unknown keys are ignored, not fatal
            }
            if (cnt.empty())
                cnt = line;
            else if (dir.empty())
                dir = line;
            else if (roi.empty())
                roi = line;
            else
                break;
        }
        std::fclose(f);
        if (cnt.empty())
            return;
        _putenv_s("MFG_DUMP", cnt.c_str());
        if (!dir.empty())
            _putenv_s("MFG_DUMP_DIR", dir.c_str());
        if (!roi.empty())
            _putenv_s("MFG_DUMP_ROI", roi.c_str());
        if (!motionText.empty())
            motion = (float) atof(motionText.c_str());
        strncpy_s(buf, cnt.c_str(), _TRUNCATE);
        g_dump.fromFile = true;
        std::error_code sec;
        const auto st = std::filesystem::last_write_time(g_dump.cfgPath, sec);
        g_dump.cfgStamp =
            sec ? -1 : (long long) st.time_since_epoch().count();
    }
    if (buf[0] == 0)
        return;
    g_dump.minMotion = motion < 0.0f ? 0.0f : motion;
    // A late artefact cannot be caught by spending the whole budget on the
    // first seconds of gameplay: `every=N` captures one group in N, so the
    // same budget spreads over a session many minutes long.
    g_dump.every = 1;
    if (!everyText.empty())
    {
        const long long ev = _strtoi64(everyText.c_str(), nullptr, 10);
        if (ev > 1)
            g_dump.every = (uint32_t) (ev > 100000 ? 100000 : ev);
    }
    g_dump.enabled = true;
    g_dump.remaining = (uint64_t) _strtoui64(buf, nullptr, 10);
    g_dump.roiW = imgW < 640 ? imgW : 640;
    g_dump.roiH = imgH < 360 ? imgH : 360;
    g_dump.roiX = (imgW - g_dump.roiW) / 2;
    g_dump.roiY = (imgH - g_dump.roiH) / 2;
    char roiEnv[96] = {};
    if (GetEnvironmentVariableA("MFG_DUMP_ROI", roiEnv, sizeof(roiEnv)) > 0)
    {
        unsigned w = 0, h = 0, x = 0, y = 0;
        if (sscanf_s(roiEnv, "%u,%u,%u,%u", &w, &h, &x, &y) == 4)
        {
            if (w > imgW) w = imgW;
            if (h > imgH) h = imgH;
            if (x > imgW - w) x = imgW - w;
            if (y > imgH - h) y = imgH - h;
            g_dump.roiW = w;
            g_dump.roiH = h;
            g_dump.roiX = x;
            g_dump.roiY = y;
        }
    }
    g_dump.pitch = ((size_t) g_dump.roiW * 4 + 255) & ~(size_t) 255;
    g_dump.size = g_dump.pitch * g_dump.roiH + 512;
    char d[MAX_PATH] = {};
    std::filesystem::path outDir;
    if (GetEnvironmentVariableA("MFG_DUMP_DIR", d, sizeof(d)) > 0)
        outDir = std::filesystem::path(d);
    else
        outDir = std::filesystem::temp_directory_path() / "mfg-framedumps";
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    // Serials continue from index.txt: a re-armed budget writes into the same
    // folder and must not overwrite the captures of the earlier arm.
    unsigned long long maxSerial = 0;
    FILE* idx = _wfopen((outDir.wstring() + L"\\index.txt").c_str(), L"r");
    if (idx != nullptr)
    {
        unsigned long long s = 0;
        while (std::fscanf(idx, "%llu", &s) == 1)
        {
            if (s > maxSerial)
                maxSerial = s;
            int c = 0;
            while ((c = std::fgetc(idx)) != '\n' && c != EOF)
                ;
            if (c == EOF)
                break;
        }
        std::fclose(idx);
    }
    g_dump.serial = maxSerial;
    g_dump.written = 0;
    g_dump.skippedStatic = 0;
    g_dump.completed = false;
    FILE* mf = _wfopen((outDir.wstring() + L"\\meta.txt").c_str(), L"w");
    if (mf != nullptr)
    {
        std::fprintf(mf, "%u %u %u %u\n", g_dump.roiW, g_dump.roiH, 4,
            g_dump.fmt);
        std::fclose(mf);
    }
    g_dump.dir = outDir.wstring();
    MFG_LOG_INFO("lsfg: dump armed roi=%ux%u at +%u+%u, %llu captures, "
        "motion gate %.2f, every %u group(s)", g_dump.roiW, g_dump.roiH,
        g_dump.roiX, g_dump.roiY, (unsigned long long) g_dump.remaining,
        (double) g_dump.minMotion, g_dump.every);
}

// The dump used to arm exactly once per host process: a budget spent during
// boot could only be redone by restarting the game (measured 2026-11-30).
// The config file is now re-read whenever its mtime changes, so rewriting it
// re-arms a fresh budget mid-session and deleting it disarms. While a budget
// is live nothing is polled, so the cost is one stat per ~30 evaluates.
void DumpPoll(ID3D12Device* device, uint32_t imgW, uint32_t imgH)
{
    if (g_dump.cfgPath.empty())
        g_dump.cfgPath = DumpConfigPath();
    if (g_dump.cfgPath.empty())
        return;
    // An MFG_DUMP environment arm is one-shot by definition: there is no
    // config file to watch, so never disarm it on a later poll.
    if (g_dump.enabled && !g_dump.fromFile)
        return;
    if (g_dump.polls++ % 30 != 0)
        return;
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(g_dump.cfgPath, ec);
    if (ec)
    {
        DumpDisarm("config removed");
        g_dump.cfgStamp = -1;
        return;
    }
    const long long stamp = (long long) t.time_since_epoch().count();
    if (stamp == g_dump.cfgStamp)
        return;
    DumpSetup(device, imgW, imgH, true);
}

bool DumpWrite(const std::wstring& path, ID3D12Resource* res)
{
    if (res == nullptr)
        return false;
    void* m = nullptr;
    const D3D12_RANGE all{0, g_dump.size};
    if (FAILED(res->Map(0, &all, &m)))        return false;
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (f != nullptr)
    {
        const uint8_t* src = static_cast<const uint8_t*>(m);
        for (uint32_t y = 0; y < g_dump.roiH; ++y)
            std::fwrite(src + (size_t) y * g_dump.pitch,
                (size_t) g_dump.roiW * 4, 1, f);
        std::fclose(f);
    }
    res->Unmap(0, nullptr);
    return f != nullptr;
}

// Mean absolute byte difference between the two ring sources, sampled on a
// coarse grid: the only motion evidence the CPU has. Costs ~29k byte compares
// for a 640x360 ROI, i.e. nothing next to the four ROI copies it follows.
float PairMotion(DumpSlot& s)
{
    const D3D12_RANGE all{0, g_dump.size};
    void* a = nullptr;
    void* b = nullptr;
    if (FAILED(s.rb[2]->Map(0, &all, &a)) || a == nullptr)
        return 999.0f;
    if (FAILED(s.rb[3]->Map(0, &all, &b)) || b == nullptr)
    {
        s.rb[2]->Unmap(0, nullptr);
        return 999.0f;
    }
    const uint8_t* pa = static_cast<const uint8_t*>(a);
    const uint8_t* pb = static_cast<const uint8_t*>(b);
    double sum = 0.0;
    uint64_t n = 0;
    for (uint32_t y = 0; y < g_dump.roiH; y += 2)
    {
        const uint8_t* ra = pa + (size_t) y * g_dump.pitch;
        const uint8_t* rb2 = pb + (size_t) y * g_dump.pitch;
        for (uint32_t x = 0; x < g_dump.roiW; x += 4)
        {
            const size_t o = (size_t) x * 4;
            sum += (double) (std::abs((int) ra[o] - (int) rb2[o]) +
                std::abs((int) ra[o + 1] - (int) rb2[o + 1]) +
                std::abs((int) ra[o + 2] - (int) rb2[o + 2]));
            n += 3;
        }
    }
    s.rb[2]->Unmap(0, nullptr);
    s.rb[3]->Unmap(0, nullptr);
    return n != 0 ? (float) (sum / (double) n) : 999.0f;
}

void DumpDrain(bool flush)
{
    for (DumpSlot& s : g_dump.pool)
    {
        if (s.stamp == 0)
            continue;
        if (!flush && g_dump.stamp - s.stamp < 5)
            continue;
        // A pair that did not move carries no phase information, so it must
        // not consume the budget either: the budget is refunded and the
        // capture dropped. This is what keeps a boot logos / loading / menu
        // phase from eating the whole run before the game has loaded.
        if (g_dump.minMotion > 0.0f)
        {
            const float motion = PairMotion(s);
            if (motion < g_dump.minMotion)
            {
                ++g_dump.skippedStatic;
                ++g_dump.remaining;
                s.stamp = 0;
                if (g_dump.skippedStatic == 1 ||
                    g_dump.skippedStatic % 50 == 0)
                {
                    MFG_LOG_INFO("lsfg: dump skipped a static pair "
                        "(motion %.2f < %.2f), %llu skipped so far",
                        (double) motion, (double) g_dump.minMotion,
                        (unsigned long long) g_dump.skippedStatic);
                }
                continue;
            }
        }
        const std::wstring serial = std::to_wstring(s.serial);
        if (s.hasReal)
        {
            DumpWrite(g_dump.dir + L"\\real_" + serial + L".raw",
                s.rb[0].Get());
        }
        DumpWrite(g_dump.dir + L"\\interp_" + serial + L".raw",
            s.rb[1].Get());
        DumpWrite(g_dump.dir + L"\\srcold_" + serial + L".raw",
            s.rb[2].Get());
        DumpWrite(g_dump.dir + L"\\srcnew_" + serial + L".raw",
            s.rb[3].Get());
        // metadata for the offline analysis: which group and slot this capture
        // belongs to, so phases can be checked per slot instead of guessed
        FILE* idx = _wfopen((g_dump.dir + L"\\index.txt").c_str(), L"a");
        if (idx != nullptr)
        {
            std::fprintf(idx, "%llu %llu %u %u %d %u %llu\n",
                (unsigned long long) s.serial,
                (unsigned long long) s.fidx, s.slot, s.count,
                s.hasReal ? 1 : 0, s.srcClass,
                (unsigned long long) s.tick);
            std::fclose(idx);
        }
        s.stamp = 0;
        ++g_dump.written;
    }
    if (g_dump.enabled && g_dump.remaining == 0 && !g_dump.completed)
    {
        g_dump.completed = true;
        MFG_LOG_INFO("lsfg: dump complete: %llu captures written, %llu static "
            "pairs skipped", (unsigned long long) g_dump.written,
            (unsigned long long) g_dump.skippedStatic);
    }
}
void DumpCapture(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList,
    uint64_t fidx, uint32_t slot, uint32_t count, ID3D12Resource* real,
    ID3D12Resource* interp, ID3D12Resource* srcOld, ID3D12Resource* srcNew,
    uint32_t srcClass)
{
    // real is tagged only on the first call of a group, so it is optional
    // here: the generated slot is what the phase analysis needs.
    if (interp == nullptr || srcOld == nullptr ||
        srcNew == nullptr || cmdList == nullptr || device == nullptr)
        return;
    const D3D12_RESOURCE_DESC rd = interp->GetDesc();
    g_dump.fmt = static_cast<uint32_t>(rd.Format);
    // Poll while nothing is captured: the config may appear, be rewritten (a
    // fresh budget, i.e. a re-arm without restarting the game) or be deleted
    // (disarm) at any point of the session.
    if (!g_dump.enabled || g_dump.remaining == 0 || g_dump.pitch == 0)
        DumpPoll(device, (uint32_t) rd.Width, (uint32_t) rd.Height);
    if (!g_dump.enabled || g_dump.remaining == 0)
        return;
    // Sampling: a budget spent on the first 20 s of a session says nothing
    // about an artefact that only shows up minutes later.
    if (g_dump.every > 1 && (uint32_t) (fidx % g_dump.every) != 0)
        return;
    if (rd.Width < g_dump.roiX + g_dump.roiW ||
        rd.Height < g_dump.roiY + g_dump.roiH)
        return;

    DumpSlot& s = g_dump.pool[g_dump.cursor];
    g_dump.cursor = (g_dump.cursor + 1) % 12;
    if (!s.rb[0] || s.allocSize != g_dump.size)
    {
        // a re-arm with another ROI or extent needs buffers of the new size;
        // the size is per slot, so a slot still holding the old one reallocs
        // even after an earlier slot already moved on
        for (int j = 0; j < 4; ++j)
            s.rb[j].Reset();
        s.allocSize = g_dump.size;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = g_dump.size;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (int j = 0; j < 4; ++j)
            if (FAILED(device->CreateCommittedResource(&hp,
                    D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                    IID_PPV_ARGS(&s.rb[j]))))
            {
                g_dump.enabled = false;
                MFG_LOG_ERROR("lsfg: dump readback alloc failed");
                return;
            }
    }    // A generated slot may arrive without OutputReal (the host tags it only on
    // the first call of a group), so only the resources that exist are copied.
    ID3D12Resource* out[4] = {real, interp, srcOld, srcNew};
    D3D12_RESOURCE_BARRIER pre[4] = {};
    D3D12_RESOURCE_BARRIER post[4] = {};
    uint32_t numBarriers = 0;
    for (int j = 0; j < 4; ++j)
    {
        if (out[j] == nullptr)
            continue;
        pre[numBarriers].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        pre[numBarriers].Transition.pResource = out[j];
        pre[numBarriers].Transition.StateBefore =
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        pre[numBarriers].Transition.StateAfter =
            D3D12_RESOURCE_STATE_COPY_SOURCE;
        pre[numBarriers].Transition.Subresource =
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        post[numBarriers] = pre[numBarriers];
        post[numBarriers].Transition.StateBefore =
            D3D12_RESOURCE_STATE_COPY_SOURCE;
        post[numBarriers].Transition.StateAfter =
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ++numBarriers;
    }
    if (numBarriers == 0)
        return;
    cmdList->ResourceBarrier(numBarriers, pre);
    for (int j = 0; j < 4; ++j)
    {
        if (out[j] == nullptr)
            continue;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = out[j];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = s.rb[j].Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = ConcreteFormat(rd.Format);
        dst.PlacedFootprint.Footprint.Width = g_dump.roiW;
        dst.PlacedFootprint.Footprint.Height = g_dump.roiH;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = (UINT) g_dump.pitch;
        D3D12_BOX box{g_dump.roiX, g_dump.roiY, 0,
            g_dump.roiX + g_dump.roiW, g_dump.roiY + g_dump.roiH, 1};
        cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    cmdList->ResourceBarrier(numBarriers, post);
    s.serial = ++g_dump.serial;
    s.fidx = fidx;
    s.slot = slot;
    s.count = count;
    s.hasReal = real != nullptr;
    s.srcClass = srcClass;
    s.tick = GetTickCount64();
    s.stamp = ++g_dump.stamp;
    --g_dump.remaining;
}

} // namespace

NVSDK_NGX_Result LsfgBackend::InitD3D12(ID3D12Device* device)
{
    if (m_bankReady)
        return NVSDK_NGX_Result_Success;

    MFG_LOG_INFO("LsfgBackend init, device=%p",
        static_cast<void*>(device));
    m_device = device;

    // locate Lossless.dll
    std::filesystem::path dll;
    char overridePath[MAX_PATH] = {};
    if (GetEnvironmentVariableA("MFG_LS_DLL", overridePath, MAX_PATH) > 0)
        dll = std::filesystem::path(overridePath);
    else
    {
        for (const char* candidate : kDllCandidates)
        {
            if (std::filesystem::exists(candidate))
            {
                dll = std::filesystem::path(candidate);
                break;
            }
        }
        // last resort: Lossless.dll dropped into the game root
        if (dll.empty())
        {
            const std::filesystem::path root = GameRootFromModule();
            const std::filesystem::path cand = root / "Lossless.dll";
            if (!root.empty() && std::filesystem::exists(cand))
                dll = cand;
        }
    }
    if (dll.empty())
    {
        MFG_LOG_ERROR("lsfg: Lossless.dll not found (set MFG_LS_DLL or "
            "install Lossless Scaling via Steam)");
        m_pipelineFailed = true;
        return NVSDK_NGX_Result_Success; // degrade to fallback copies
    }
    MFG_LOG_INFO("lsfg: using %s", dll.string().c_str());

    try
    {
        const auto resources = lsfg::ExtractRcData(dll);
        MFG_LOG_INFO("lsfg: %zu RT_RCDATA resources", resources.size());
        if (!m_bank.Load(device, resources))
        {
            MFG_LOG_ERROR("lsfg: shader bank failed: %s", m_bank.m_error.c_str());
            m_pipelineFailed = true;
            return NVSDK_NGX_Result_Success;
        }
        m_bankReady = true;
    }
    catch (const std::exception& e)
    {
        MFG_LOG_ERROR("lsfg: extraction failed: %s", e.what());
        m_pipelineFailed = true;
        return NVSDK_NGX_Result_Success;
    }

    return NVSDK_NGX_Result_Success;
}

void LsfgBackend::RetirePipeline()
{
    if (m_pipelineReady && m_pipeline != nullptr)
        m_retired.push_back(std::move(m_pipeline));
    m_pipeline = std::make_unique<lsfg::Pipeline>();
    m_pipelineReady = false;
    // Keep the last three: each evaluate is one frame, so anything older has
    // certainly left the GPU queue.
    while (m_retired.size() > 3)
        m_retired.erase(m_retired.begin());
}

bool LsfgBackend::EnsurePipeline(uint32_t width, uint32_t height,
        uint32_t slices, DXGI_FORMAT sourceFormat)
{
    if (m_pipelineFailed || !m_bankReady)
        return false;
    if (width == 0 || height == 0 || slices == 0)
        return false;

    const uint32_t flow = static_cast<uint32_t>(g_settings.lsFlow.load());

    // Extent, format or flow-scale change (resolution switch, DLSS preset,
    // the tab slider): every transient of the graph is sized for the old
    // value, so the graph must be rebuilt - keeping it would make the ring
    // copy source frames of a different size (CopyResource rejects that:
    // device removal) or keep the old flow resolution while the constant
    // buffer claims the new one.
    const bool shapeChanged = m_pipelineReady &&
        (width != m_pipelineW || height != m_pipelineH ||
         sourceFormat != m_pipelineFormat || flow != m_pipelineFlow);

    // GROW-ONLY on the generated-frame count. Dynamic MFG changes the count
    // continuously, and every rebuild retires a whole graph: doing that per
    // frame is how a "dynamic" session crashed. Fewer frames than the graph
    // holds are handled by rewriting the phases instead (SetPhaseCount).
    const bool needsMorePasses =
        m_pipelineReady && slices > m_pipeline->GenCount();

    if (shapeChanged || needsMorePasses)
    {
        MFG_LOG_INFO("lsfg: rebuilding the graph %ux%u fmt=%u gen=%u flow=1/%u "
            "(was %ux%u fmt=%u gen=%u flow=1/%u)", width, height,
            static_cast<unsigned>(sourceFormat), slices, flow, m_pipelineW,
            m_pipelineH, static_cast<unsigned>(m_pipelineFormat),
            m_pipelineSlices, m_pipelineFlow);
        RetirePipeline();
        m_fidx = 0; // the new ring starts empty
    }

    if (!m_pipelineReady)
    {
        if (!m_pipeline->Init(m_device, m_bank, {width, height}, flow, slices,
                sourceFormat))
        {
            m_pipelineFailed = true;
            return false;
        }
        m_pipelineW = width;
        m_pipelineH = height;
        m_pipelineSlices = slices;
        m_pipelineFormat = sourceFormat;
        m_pipelineFlow = flow;
        m_pipelineReady = true;
    }

    // Same graph, different number of generated frames this group.
    m_pipeline->SetPhaseCount(slices);
    return true;
}

bool LsfgBackend::EnsureUiPass()
{
    if (!m_ui.Ready() && !m_uiFailed)
    {
        if (!m_ui.Init(m_device))
        {
            m_uiFailed = true;
            MFG_LOG_INFO("ui: composite disabled (init failed)");
        }
        else if (m_calls <= 3)
        {
            MFG_LOG_INFO("lsfg: stage=ui-ready");
        }
    }
    return m_ui.Ready();
}

bool LsfgBackend::CompositeUi(ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* ringSlot, ID3D12Resource* backbuffer,
    ID3D12Resource* src, ID3D12Resource* dst,
    const D3D12_RESOURCE_DESC& interpDesc, uint32_t mode,
    ID3D12Resource* uiTex, uint32_t dstSlice)
{
    if (!g_settings.uiComposite.load() || ringSlot == nullptr ||
        backbuffer == nullptr || src == nullptr || dst == nullptr)
        return false;
    // modes 2/3/4 consume a UI tag; without it there is nothing to do
    if (mode >= 2 && uiTex == nullptr)
        return false;
    // The pass pairs pixels 1:1 across all four inputs; a mismatched
    // backbuffer (subrect host, render-res capture) would shift the UI
    // instead of recomposing it, so it is treated as absent.
    {
        const D3D12_RESOURCE_DESC bbDesc = backbuffer->GetDesc();
        const D3D12_RESOURCE_DESC hdDesc = ringSlot->GetDesc();
        if (bbDesc.Width != interpDesc.Width ||
            bbDesc.Height != interpDesc.Height ||
            hdDesc.Width != interpDesc.Width ||
            hdDesc.Height != interpDesc.Height)
        {
            if (!m_uiMismatchLogged)
            {
                m_uiMismatchLogged = true;
                MFG_LOG_INFO("lsfg: ui pass skipped, extents differ "
                    "(bb %ux%u hudless %ux%u interp %ux%u)",
                    (unsigned) bbDesc.Width, (unsigned) bbDesc.Height,
                    (unsigned) hdDesc.Width, (unsigned) hdDesc.Height,
                    (unsigned) interpDesc.Width, (unsigned) interpDesc.Height);
            }
            return false;
        }
    }
    if (!EnsureUiPass())
        return false;
    const float cutoff =
        static_cast<float>(g_settings.uiCutoff.load()) / 100.0f;
    // One dispatch, reading the graph's output and writing the host's target
    // at the slice this call owns. No copy back: that was a second full-frame
    // write per slot.
    m_ui.Dispatch(cmdList, ringSlot, backbuffer, src, uiTex,
        static_cast<uint32_t>(interpDesc.Width),
        static_cast<uint32_t>(interpDesc.Height), cutoff, mode,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dst, dstSlice);
    if (mode == 1 && !m_temporalLogged)
    {
        m_temporalLogged = true;
        MFG_LOG_INFO("lsfg: stage=ui-temporal (no usable hudless: UI "
            "masked from consecutive backbuffers)");
    }
    if (m_calls <= 3)
    {
        if (mode == 0)
            MFG_LOG_INFO("lsfg: stage=ui-composite");
        else if (mode == 1)
            MFG_LOG_INFO("lsfg: stage=ui-composite (temporal)");
        else
            MFG_LOG_INFO("lsfg: stage=ui-recompose mode=%u", mode);
    }
    return true;
}

NVSDK_NGX_Result LsfgBackend::EvaluateD3D12(ID3D12GraphicsCommandList* cmdList,
        NVSDK_NGX_Parameter* params)
{
    ++m_calls;
    DumpDrain(false);
    // Retired graphs are only dropped once the frames referencing them are
    // long gone (see RetirePipeline).
    while (m_retired.size() > 3)
        m_retired.erase(m_retired.begin());

    // A long gap means the host stopped evaluating frame generation (menu,
    // loading, pause, FG toggled) and the ring no longer holds a consecutive
    // pair. Hosts are supposed to raise DLSSG.Reset for that, but measurement
    // says the tag is not always there: treat a stall like a reset, so the
    // first group after it duplicates the real frame instead of interpolating
    // across minutes of scene change. The log line is also the quickest way
    // to see from a session whether frame generation came back at all.
    const uint64_t nowMs = GetTickCount64();
    const bool stalled =
        m_lastCallMs != 0 && nowMs - m_lastCallMs > 500;
    if (stalled)
        MFG_LOG_INFO("lsfg: evaluate resumed after %llu ms (call#%llu, "
            "fidx=%llu)", (unsigned long long) (nowMs - m_lastCallMs),
            m_calls, m_fidx);
    m_lastCallMs = nowMs;

    ID3D12Resource* backbuffer = GetResource(params, "DLSSG.Backbuffer");
    ID3D12Resource* hudless = GetResource(params, "DLSSG.HUDLess");
    ID3D12Resource* outputReal = GetResource(params, "DLSSG.OutputReal");
    ID3D12Resource* outputInterpolated =
        GetResource(params, "DLSSG.OutputInterpolated");

    // SL DLSS-G tagging (ProgrammingGuideDLSS_G.md 5.1/5.2): games may
    // tag a UI layer on top of the hudless color. kBufferTypeUIAlpha
    // arrives as DLSSG.UIAlpha, kBufferTypeUIColorAndAlpha as DLSSG.UI;
    // when both are tagged the guide prefers UIAlpha.
    ID3D12Resource* uiAlpha = GetResource(params, "DLSSG.UIAlpha");
    ID3D12Resource* uiColor = GetResource(params, "DLSSG.UI");

    // "UI recomposition" off means: consume no UI input at all. Interpolating
    // the hudless and then skipping the recomposition would present a
    // HUD-less generated slot next to the real one, i.e. the HUD blinking at
    // the slot rate - which is what a switch that reads "do less UI work"
    // must never do. Dropping the tags here reproduces exactly the pipeline
    // of OptiScaler's Advanced -> DisableHudless (interpolate the presented
    // frame, HUD included), so the two switches agree.
    if (!g_settings.uiComposite.load())
    {
        hudless = nullptr;
        uiAlpha = nullptr;
        uiColor = nullptr;
    }

    // Input preview (tab dropdown): bypass the graph entirely and write the
    // selected diagnostic to both outputs, so what is on screen IS what the
    // host delivers or what we make of it. Frames without the needed input
    // fall through to the normal pipeline.
    //
    //   1 = raw HUDLessColor (the tagged capture, untouched)
    //   2 = "detected UI": the pixels the composite takes from the real frame,
    //       everything else black - the only way to see the delta mask,
    //       because the DLSSG.UI/UIAlpha tags do not reach D3D12 providers.
    const int preview = g_settings.inputPreview.load();
    if ((preview == 1 || preview == 2) && cmdList != nullptr)
    {
        if (preview == 2)
        {
            if (hudless == nullptr || backbuffer == nullptr ||
                outputInterpolated == nullptr)
            {
                if ((m_previewAbsentLogged & 2) == 0)
                {
                    m_previewAbsentLogged |= 2;
                    MFG_LOG_INFO("lsfg: preview: no HUDLess tag to detect UI "
                        "from, normal pipeline");
                }
            }
            else if (EnsureUiPass())
            {
                const float cutoff =
                    static_cast<float>(g_settings.uiCutoff.load()) / 100.0f;
                // mode 5 only reads the delta mask; the tagged capture arrives
                // in COPY_DEST (contract assumption, same as the graph source)
                // preview: the mask is written straight into the host output,
                // the (unused) source is our own texture so nothing is sampled
                // and written through the same view
                ID3D12Resource* maskSrc =
                    m_ui.PrepareSource(outputInterpolated->GetDesc());
                auto drawMask = [&](ID3D12Resource* dst) {
                    const D3D12_RESOURCE_DESC d = dst->GetDesc();
                    m_ui.Dispatch(cmdList, hudless, backbuffer, maskSrc,
                        nullptr, static_cast<uint32_t>(d.Width),
                        static_cast<uint32_t>(d.Height), cutoff, 5,
                        D3D12_RESOURCE_STATE_COPY_DEST, dst, 0);
                };
                if (maskSrc != nullptr)
                {
                    drawMask(outputInterpolated);
                    if (outputReal != nullptr)
                    {
                        if (SameFamily(outputReal->GetDesc().Format,
                                outputInterpolated->GetDesc().Format) &&
                            outputReal->GetDesc().Width ==
                                outputInterpolated->GetDesc().Width &&
                            outputReal->GetDesc().Height ==
                                outputInterpolated->GetDesc().Height)
                        {
                            CopyFrame(cmdList, outputReal, outputInterpolated,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        }
                        else
                        {
                            drawMask(outputReal);
                        }
                    }
                    if (m_calls <= 3 ||
                        (m_previewLogged && (m_calls % 500) == 0))
                        MFG_LOG_INFO("lsfg: preview: detected UI mask on "
                            "outputs (call#%llu, cutoff %.3f)", m_calls,
                            cutoff);
                    m_previewLogged = true;
                    return NVSDK_NGX_Result_Success;
                }
            }
        }
        else
        {
            static const char* const kPreviewSources[] = {
                "", "DLSSG.HUDLess",
            };
            ID3D12Resource* previewRes =
                GetResource(params, "DLSSG.HUDLess");
            if (previewRes == nullptr)
            {
                if ((m_previewAbsentLogged & 1) == 0)
                {
                    m_previewAbsentLogged |= 1;
                    MFG_LOG_INFO("lsfg: preview: %s not provided, normal "
                        "pipeline", kPreviewSources[1]);
                }
            }
            else
            {
                bool previewed = false;
                if (outputReal != nullptr && SameFamily(
                        outputReal->GetDesc().Format,
                        previewRes->GetDesc().Format))
                {
                    CopyFrame(cmdList, outputReal, previewRes,
                        D3D12_RESOURCE_STATE_COPY_DEST);
                    previewed = true;
                }
                if (outputInterpolated != nullptr && SameFamily(
                        outputInterpolated->GetDesc().Format,
                        previewRes->GetDesc().Format))
                {
                    CopyFrame(cmdList, outputInterpolated, previewRes,
                        D3D12_RESOURCE_STATE_COPY_DEST);
                    previewed = true;
                }
                if (previewed)
                {
                    if (m_calls <= 3 ||
                        (m_previewLogged && (m_calls % 500) == 0))
                        MFG_LOG_INFO("lsfg: preview: raw HUDLessColor on "
                            "outputs (call#%llu)", m_calls);
                    m_previewLogged = true;
                    return NVSDK_NGX_Result_Success;
                }
            }
        }
    }

    // Slot identity. Two shapes reach a provider for the same group:
    //   burst    - one call per real frame carrying the whole group (one
    //              OutputInterpolated array, or a single 2D target when only
    //              one frame is generated);
    //   per-slot - N calls per real frame, DLSSG.MultiFrameCount = N,
    //              DLSSG.MultiFrameIndex = 1..N, one 2D target each. That is
    //              the shape ANR's replay harness and OptiScaler's FlipMeter
    //              use, and the only one that can carry multi frame.
    // Both are handled below: what matters is whether this call starts the
    // group (ring copy + prepass) or only adds one generated frame to it.
    void* rawIndex = nullptr;
    bool hasIndex = params->Get("DLSSG.MultiFrameIndex", &rawIndex) ==
            NVSDK_NGX_Result_Success && rawIndex != nullptr;
    unsigned long long frameIndex = hasIndex
        ? (unsigned long long)(uintptr_t) rawIndex : 0ULL;
    if (!hasIndex)
    {
        // Some hosts store the index as a scalar. Accept it only inside the
        // range a slot label can have, so pointer-typed storage never reads
        // as an index.
        unsigned indexValue = 0;
        if (params->Get("DLSSG.MultiFrameIndex", &indexValue) ==
                NVSDK_NGX_Result_Success && indexValue >= 1 && indexValue <= 8)
        {
            hasIndex = true;
            frameIndex = indexValue;
        }
    }
    void* rawCount = nullptr;
    bool hasCount = params->Get("DLSSG.MultiFrameCount", &rawCount) ==
            NVSDK_NGX_Result_Success && rawCount != nullptr;
    unsigned long long countValue = hasCount
        ? (unsigned long long)(uintptr_t) rawCount : 0ULL;
    if (!hasCount)
    {
        unsigned count = 0;
        if (params->Get("DLSSG.MultiFrameCount", &count) ==
                NVSDK_NGX_Result_Success && count > 0 && count <= 8)
        {
            hasCount = true;
            countValue = count;
        }
    }
    // A host that numbers the call is only a different shape of the same
    // contract while a group has ONE generated frame (one target handed over
    // = this call owns the group whatever the label says). More than one
    // needs the per-slot path, decided below once the target's shape is
    // known.
    const bool numberedGroup = hasCount && countValue > 1;

    ID3D12Resource* source = hudless != nullptr ? hudless : backbuffer;
    const D3D12_RESOURCE_STATES sourceState = hudless != nullptr
        ? D3D12_RESOURCE_STATE_COPY_DEST
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // TEMP instrumentation: slot identity + resource pointers per call
    if (m_calls <= 12 || (m_calls % 500) == 0)
        MFG_LOG_INFO("lsfg: call#%llu mfiHas=%d mfi=%llu | mfcHas=%d mfc=%llu | numbered=%d | hudless=%p bb=%p real=%p interp=%p",
            m_calls, (int) hasIndex, frameIndex, (int) hasCount, countValue,
            (int) numberedGroup, (void*) hudless, (void*) backbuffer,
            (void*) outputReal, (void*) outputInterpolated);

    // once per session: which optional nvngx inputs the host provides
    // (DLSSG.UI/UIAlpha would allow exact UI recomposition without a
    // usable hudless; logged so the next session can decide)
    if (m_calls == 5)
    {
        static const char* const kOptionalInputs[] = {
            "DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.NoWarp",
            "DLSSG.BidirectionalDistortionField",
        };
        bool any = false;
        for (const char* key : kOptionalInputs)
        {
            ID3D12Resource* r = GetResource(params, key);
            if (r != nullptr)
            {
                MFG_LOG_INFO("lsfg: nvngx optional input %s present (%p)",
                    key, (void*) r);
                any = true;
            }
        }
        if (!any)
            MFG_LOG_INFO("lsfg: nvngx optional inputs "
                "(UI/UIAlpha/NoWarp/DistortionField) all absent");
    }

    // DLSS-G reset contract: the host raises DLSSG.Reset on scene cuts,
    // camera teleports, resolution changes and menu transitions. The graph
    // carries temporal state (alpha1 T=2/3, beta0 rotation 3, gamma phases),
    // so interpolating across a cut emits garbage for several groups: the
    // offline harness reproduces it (recovered shift jumps from the steady
    // -0.7 px to +25 px on the frame after a change). Re-priming is the
    // contract-conforming answer: clear the transients, duplicate the real
    // frame for this group, then resume.
    unsigned resetFlag = 0;
    const bool reset = params->Get("DLSSG.Reset", &resetFlag) ==
            NVSDK_NGX_Result_Success && resetFlag != 0;

    // A ring must never mix content classes: a pair that straddles a
    // hudless/backbuffer switch interpolates "scene" against "scene + UI",
    // which smears or doubles the UI for one group. Hosts drop the hudless
    // tag on menus, cutscenes and loading screens, so every such transition
    // hits this.
    const uint32_t contentClass = hudless != nullptr ? 1u : 2u;
    const bool classChanged =
        m_contentClass != 0 && contentClass != m_contentClass;
    if (classChanged)
        MFG_LOG_INFO("lsfg: source class %u -> %u, re-priming the ring",
            m_contentClass, contentClass);
    m_contentClass = contentClass;
    // A re-prime can land on ANY slot of a group: some hosts raise
    // DLSSG.Reset every call, and a hudless tag flip lands wherever it lands.
    // The event itself is logged below, once the slot numbering is known.
    const bool reprimeNow = reset || classChanged || stalled;
    const char* reprimeWhy = reset ? "DLSSG.Reset"
        : classChanged ? "source class change"
        : stalled ? "stall" : "";
    if (reprimeNow)
    {
        ++m_resets;
        m_fidx = 0;
    }

    // Blend-style fill used whenever the graph cannot run (first frame,
    // unsupported format, one-Evaluate-per-slot mode, init failure).
    // dstSlot defaults to OutputInterpolated; the first group of a chain fills
    // the graph's own texture instead when the composition runs (it is the
    // only writer of the host target then).
    auto fallback = [&](ID3D12Resource* dstSlot = nullptr)
    {
        if (dstSlot == nullptr)
            dstSlot = outputInterpolated;
        ++m_fallbacks;
        // CopyResource is valid between TYPELESS and typed members of the
        // same family (typeless casting); skip everything else instead of
        // risking a device removal (the slot keeps its previous content).
        if (outputReal != nullptr && backbuffer != nullptr &&
            SameFamily(outputReal->GetDesc().Format,
                backbuffer->GetDesc().Format))
            CopyFrame(cmdList, outputReal, backbuffer,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        // The generated slot gets the PRESENTED frame, not the hudless. A
        // hudless is only half an image: when a host keeps a flat/stale
        // capture tagged (allowed by the guide for intro/menu/video phases)
        // or when the composite is skipped, copying it shows a blank slot
        // next to the real one - measured as a white flash over a logo video.
        // Duplicating the real frame costs one interpolated slot and is
        // never visually wrong. Fall back to the hudless only when the
        // backbuffer itself cannot be copied.
        ID3D12Resource* fill = nullptr;
        D3D12_RESOURCE_STATES fillState =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (backbuffer != nullptr)
        {
            fill = backbuffer;
            fillState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
        else if (source != nullptr)
        {
            fill = source;
            fillState = sourceState;
        }
        if (dstSlot != nullptr && fill != nullptr &&
            SameFamily(dstSlot->GetDesc().Format,
                fill->GetDesc().Format) &&
            dstSlot->GetDesc().Width == fill->GetDesc().Width &&
            dstSlot->GetDesc().Height == fill->GetDesc().Height)
            CopyFrame(cmdList, dstSlot, fill, fillState);
    };

    // hudless availability stretches: some game phases (menus and
    // loading screens) stop tagging HUDLessColor; log the transitions
    // so dump sessions can be correlated with the exact mode.
    {
        if (hudless == nullptr)
        {
            if (g_nullStreak == 0)
                MFG_LOG_INFO("lsfg: hudless=null stretch begins "
                    "(call#%llu)", m_calls);
            ++g_nullStreak;
        }
        else if (g_nullStreak > 0)
        {
            MFG_LOG_INFO("lsfg: hudless back after %llu null groups",
                g_nullStreak);
            g_nullStreak = 0;
        }
    }

    if (source == nullptr || cmdList == nullptr ||
        outputInterpolated == nullptr)
    {
        fallback();
        return NVSDK_NGX_Result_Success;
    }

    // resolution + slice contract for the graph
    const D3D12_RESOURCE_DESC srcDesc = source->GetDesc();
    const D3D12_RESOURCE_DESC interpDesc = outputInterpolated->GetDesc();
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        interpDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
    {
        fallback();
        return NVSDK_NGX_Result_Success;
    }
    if (!IsSupportedFormat(m_device, srcDesc.Format) ||
        !IsSupportedFormat(m_device, interpDesc.Format))
    {
        if (!m_formatWarned)
        {
            MFG_LOG_INFO("lsfg: source format %u / interp format %u not "
                "supported, staying on blend fallback",
                srcDesc.Format, interpDesc.Format);
            m_formatWarned = true;
        }
        fallback();
        return NVSDK_NGX_Result_Success;
    }
    if (srcDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM &&
        interpDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM &&
        !m_rgb10Logged)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        fs.Format = srcDesc.Format;
        m_device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs,
            sizeof(fs));
        MFG_LOG_INFO("lsfg: R10G10B10A2 pair accepted, support2=0x%x "
            "(typed store=%d)", (unsigned) fs.Support2,
            (int) ((fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0));
        m_rgb10Logged = true;
    }

    // Guide 5.1: the hudless extents must match the final color buffer. A
    // host that tags a differently sized hudless (render-res capture, odd
    // subrect) is not judged, but the graph cannot run at two extents.
    if (srcDesc.Width != interpDesc.Width ||
        srcDesc.Height != interpDesc.Height)
    {
        if (!m_extentWarned)
        {
            m_extentWarned = true;
            MFG_LOG_INFO("lsfg: source %ux%u != interp %ux%u, staying on "
                "blend fallback", (unsigned) srcDesc.Width,
                (unsigned) srcDesc.Height, (unsigned) interpDesc.Width,
                (unsigned) interpDesc.Height);
        }
        fallback();
        return NVSDK_NGX_Result_Success;
    }

    // Group shape. "Per-slot" means the host NUMBERS the calls
    // (MultiFrameCount > 1) and each call carries the next generated frame.
    // The target is an ARRAY of count slices on both measured hosts and
    // MultiFrameIndex names the slice to write, so the resource shape says
    // nothing about the call shape: an earlier version read depth > 1 as
    // "the whole group arrives in one call", regenerated every slice on every
    // call and advanced the ring twice per real frame - half the pairs
    // degenerated into (F_n, F_n), which is the judder seen at x3+.
    const bool perSlot = numberedGroup;
    const uint32_t arraySize = interpDesc.DepthOrArraySize
        ? static_cast<uint32_t>(interpDesc.DepthOrArraySize) : 1u;
    const uint32_t groupCount = perSlot
        ? static_cast<uint32_t>(countValue) : arraySize;
    const uint32_t slotIndex = perSlot
        ? static_cast<uint32_t>(std::min<unsigned long long>(
              std::max<unsigned long long>(frameIndex, 1ULL), countValue))
        : 1u;
    const bool groupStart = slotIndex <= 1;
    const bool groupEnd = !perSlot || slotIndex >= groupCount;
    // Every re-prime, with the slot it landed on: a host that raises Reset on
    // every call used to be invisible because the line was sampled on the
    // frame-call cadence. Bounded instead: the first 20 and then every 500th.
    if (reprimeNow && (m_resets <= 20 || (m_resets % 500) == 0))
        MFG_LOG_INFO("lsfg: re-priming the ring (%s, call#%llu slot=%u/%u%s)",
            reprimeWhy, m_calls, slotIndex, groupCount,
            groupStart ? "" : " mid-group");

    // A host that numbers its calls is the only one that can ask for a single
    // slice, but until such a call has actually been seen a group is filled
    // completely on its first call: that keeps hosts which pack the whole
    // group into one call correct, at the price of one redundant group.
    if (perSlot && slotIndex > 1)
        m_sawIndexedCall = true;
    const bool fillAll = !perSlot || !m_sawIndexedCall;

    // Where this call's generated image goes. The index selects an ARRAY SLICE
    // only when the host actually hands over an array (measured: it usually
    // does not - one 2D target is reused for every slot, and the index then
    // only selects the PHASE). Treating the index as a slice on a 2D target
    // made the UI pass skip every second slot, i.e. the HUD blinked at x3+.
    const uint32_t dstSlice =
        (arraySize > 1 && !fillAll) ? (slotIndex - 1) : 0u;

    if (perSlot && slotIndex == 1 && !m_perslotLogged)
    {
        m_perslotLogged = true;
        MFG_LOG_INFO("lsfg: per-slot multi frame: %u generated frames per "
            "real frame (%ux presented)", groupCount, groupCount + 1);
    }

    // Group completeness. Streamline presents the real frame always but MAY
    // drop an interpolated one ("if it lands too close to the previous
    // present", guide 13.0), and a dropped slot breaks the cadence for the
    // rest of that group. Counting groups that never reached their full slot
    // count is the only way to tell that apart from reconstruction quality:
    // "a few seconds smooth, a few seconds juddering" is the signature of
    // drops tracking the game's frame time, not of the graph.
    if (perSlot)
    {
        if (groupStart)
        {
            if (m_groupTarget != 0 && m_groupSlots < m_groupTarget)
                ++m_shortGroups;
            ++m_groups;
            m_groupSlots = 1;
            m_groupTarget = groupCount;
            // Group-to-group interval: the provider cannot see presents, but
            // the rate at which the host asks for groups IS the game's frame
            // time. Its jitter is what makes interpolated slots land unevenly,
            // so it is logged next to the slot count: "a few seconds judder"
            // with a max far above the average is frame-time variance, not the
            // graph.
            if (m_groupStartMs != 0)
            {
                const uint32_t dt =
                    static_cast<uint32_t>(nowMs - m_groupStartMs);
                m_groupDtSum += dt;
                if (dt > m_groupDtMax)
                    m_groupDtMax = dt;
            }
            m_groupStartMs = nowMs;
            if ((m_groups % 120) == 0)
            {
                const uint32_t avg = m_groupDtSum / 120u;
                MFG_LOG_INFO("lsfg: per-slot groups=%llu short=%llu "
                    "(host skipped slots) frame time avg=%ums max=%ums",
                    m_groups, m_shortGroups, avg, m_groupDtMax);
                m_groupDtSum = 0;
                m_groupDtMax = 0;
            }
        }
        else
        {
            ++m_groupSlots;
        }
    }

    if (m_calls <= 3)
        MFG_LOG_INFO("lsfg: eval#%llu fidx=%llu src fmt=%u flags=0x%x | interp "
            "fmt=%u flags=0x%x group=%u array=%u",
            m_calls, m_fidx, static_cast<unsigned>(srcDesc.Format),
            static_cast<unsigned>(srcDesc.Flags),
            static_cast<unsigned>(interpDesc.Format),
            static_cast<unsigned>(interpDesc.Flags), groupCount,
            static_cast<unsigned>(interpDesc.DepthOrArraySize));

    if (!EnsurePipeline(static_cast<uint32_t>(srcDesc.Width),
            static_cast<uint32_t>(srcDesc.Height), groupCount, srcDesc.Format))
    {
        fallback();
        return NVSDK_NGX_Result_Success;
    }

    // The ring was built in the first supported source format; a source
    // from a different family could not be copied into it (the fallback
    // keeps the previous slot content instead of risking a device removal).
    if (m_pipeline->Source(0) == nullptr ||
        !SameFamily(m_pipeline->Source(0)->GetDesc().Format, srcDesc.Format))
    {
        fallback();
        return NVSDK_NGX_Result_Success;
    }

    // ring: store the incoming frame into slot (fidx & 1). Only the call that
    // starts the group carries a new real frame; the other slots of the same
    // group interpolate the pair that is already there.
    ID3D12Resource* ring = m_pipeline->Source(
        static_cast<uint32_t>(m_fidx & 1));
    if (groupStart)
    {
        const D3D12_RESOURCE_BARRIER pre[] = {
            Transition(ring, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COPY_DEST),
            Transition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE),
        };
        cmdList->ResourceBarrier(2, pre);
        cmdList->CopyResource(ring, source);
        const D3D12_RESOURCE_BARRIER post[] = {
            Transition(ring, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState),
        };
        cmdList->ResourceBarrier(2, post);
    }

    // composite input selection per the guide: UI tags take priority
    // (UIAlpha over UI Color+Alpha), then the hudless delta, then the
    // opt-in temporal mask. A UI tag that does not match the
    // interpolated extent is treated as absent, not judged.
    uint32_t compMode = 0xFFFFFFFFu;
    ID3D12Resource* uiTex = nullptr;
    {
        auto usable = [&](ID3D12Resource* r) -> ID3D12Resource* {
            if (r == nullptr)
                return nullptr;
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                d.Width == interpDesc.Width &&
                d.Height == interpDesc.Height)
                return r;
            if (!m_uiMismatchLogged)
            {
                m_uiMismatchLogged = true;
                MFG_LOG_INFO("lsfg: ui tag extent %ux%u != interp %ux%u, "
                    "treated as absent", (unsigned) d.Width,
                    (unsigned) d.Height,
                    (unsigned) interpDesc.Width,
                    (unsigned) interpDesc.Height);
            }
            return nullptr;
        };
        ID3D12Resource* uiAlphaOk = usable(uiAlpha);
        ID3D12Resource* uiColorOk = usable(uiColor);
        if (uiAlphaOk != nullptr)
        {
            uiTex = uiAlphaOk;
            compMode = hudless != nullptr ? 3 : 4;
        }
        else if (uiColorOk != nullptr)
        {
            uiTex = uiColorOk;
            compMode = 2;
        }
        else if (hudless != nullptr)
            compMode = 0;
        else if (g_settings.temporalUi.load())
            compMode = 1;
        if (uiTex != nullptr && !m_uiTagLogged)
        {
            m_uiTagLogged = true;
            MFG_LOG_INFO("lsfg: ui tag in use: %s fmt=%u %ux%u -> "
                "composite mode %u",
                compMode == 2 ? "DLSSG.UI" : "DLSSG.UIAlpha",
                (unsigned) uiTex->GetDesc().Format,
                (unsigned) uiTex->GetDesc().Width,
                (unsigned) uiTex->GetDesc().Height, compMode);
        }
    }

    // Where the graph writes, and who composes the UI. When the composition
    // runs, the graph renders into a texture this pass owns and the
    // composition is the ONLY writer of the host's target: the frame is
    // written once per slot instead of being written by the graph and copied
    // over. That extra full-frame write per slot is what let the pacer
    // occasionally read a slot after the next one had overwritten it -
    // measured as judder that vanished with UI recomposition off.
    bool composeUi = compMode != 0xFFFFFFFFu && g_settings.uiComposite.load();
    ID3D12Resource* genTarget = outputInterpolated;
    uint32_t genArraySize = arraySize;
    uint32_t genSliceBase = dstSlice;
    if (composeUi)
    {
        if (fillAll && arraySize > 1)
        {
            // Legacy shape: the whole group in one call with several slices.
            // No measured host does this and composing it needs a per-slice
            // loop, so such a group is generated without recomposition.
            if (!m_wholeGroupUiLogged)
            {
                m_wholeGroupUiLogged = true;
                MFG_LOG_INFO("lsfg: whole-group call with %u slices, UI "
                    "recomposition skipped for that shape", arraySize);
            }
            composeUi = false;
        }
        else if (EnsureUiPass())
        {
            ID3D12Resource* own = m_ui.PrepareSource(interpDesc);
            if (own != nullptr)
            {
                genTarget = own;
                genArraySize = 1;
                genSliceBase = 0;
            }
            else
            {
                composeUi = false;
            }
        }
        else
        {
            composeUi = false;
        }
    }

    if (m_fidx == 0)
    {
        // first real frame of a chain: zero the transient images, blend the
        // group. Every slot of that first group duplicates the real frame:
        // with nothing in the ring there is no pair to interpolate.
        // A re-prime that landed mid-group (slot 2..N) must still clear: its
        // first slot was already presented, and skipping the clears would
        // leave the graph resuming from stale temporal state. Clearing twice
        // in one group is harmless.
        if (groupStart || reprimeNow)
        {
            if (m_calls <= 3)
                MFG_LOG_INFO("lsfg: stage=clears");
            m_pipeline->RecordClears(cmdList);
        }
        // The composition is the only writer of the host target when it runs,
        // so the duplicated frame has to land in the graph's texture.
        fallback(composeUi ? genTarget : outputInterpolated);
        if (compMode != 0xFFFFFFFFu && composeUi)
        {
            if (!CompositeUi(cmdList,
                    m_pipeline->Source(static_cast<uint32_t>(m_fidx & 1)),
                    backbuffer, genTarget, outputInterpolated, interpDesc,
                    compMode, uiTex, dstSlice))
            {
                // Nothing wrote the host slot: presenting it untouched would
                // show the previous group's frame. Fill it instead.
                fallback(outputInterpolated);
            }
        }
    }
    else
    {
        // The pair (F_{fidx-1}, F_fidx) now sits in the ring: generate. A
        // per-slot session logs its first groups in full: the slot labels are
        // the only way to tell from the log whether the host really walks
        // 1..N per real frame and whether every slot got generated.
        if (m_calls <= 3 || (perSlot && m_calls <= 60))
            MFG_LOG_INFO("lsfg: stage=graph fidx=%llu slot=%u/%u", m_fidx,
                slotIndex, groupCount);
        m_pipeline->RecordGraph(cmdList, m_fidx, genTarget,
            genArraySize, groupStart,
            fillAll ? -1 : static_cast<int>(slotIndex) - 1,
            genSliceBase);
        ++m_generations;
        if (m_calls <= 3)
            MFG_LOG_INFO("lsfg: stage=graph-done");
        if (outputReal != nullptr && backbuffer != nullptr)
        {
            // DLSS-G present contract (interp-first): each group is
            // presented as [OutputInterpolated, OutputReal], so
            // OutputReal must hold the CURRENT real frame that closes
            // the interpolated pair. Filling it with the previous ring
            // frame shifts half the presented slots back in time
            // (visible oscillation under camera/character motion).
            if (SameFamily(outputReal->GetDesc().Format,
                    backbuffer->GetDesc().Format))
            {
                CopyFrame(cmdList, outputReal, backbuffer,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            else if (!m_realMismatchLogged)
            {
                // The real slot is presented every group: leaving it alone
                // keeps an older frame on screen (motion oscillates), so
                // this needs to be visible in the log rather than silent.
                m_realMismatchLogged = true;
                MFG_LOG_INFO("lsfg: real slot fmt %u != backbuffer fmt %u, "
                    "OutputReal left untouched",
                    (unsigned) outputReal->GetDesc().Format,
                    (unsigned) backbuffer->GetDesc().Format);
            }
        }
        // mode 1 (temporal) reads the previous backbuffer from the
        // ring; every other mode reads the current slot (which holds
        // the hudless frame when tagged). The composition writes the host's
        // target directly, reading the graph's output from genTarget.
        if (compMode != 0xFFFFFFFFu && composeUi)
        {
            if (!CompositeUi(cmdList,
                    compMode == 1
                        ? m_pipeline->Source(
                            static_cast<uint32_t>((m_fidx + 1) & 1))
                        : m_pipeline->Source(
                            static_cast<uint32_t>(m_fidx & 1)),
                    backbuffer, genTarget, outputInterpolated, interpDesc,
                    compMode, uiTex, dstSlice))
            {
                // Same rule as above: a host slot left unwritten is presented
                // as the previous group's frame, i.e. an older image.
                fallback(outputInterpolated);
            }
        }
    }

    DumpCapture(m_device, cmdList, m_fidx, slotIndex, groupCount,
        outputReal, outputInterpolated,
        m_pipeline->Source(static_cast<uint32_t>((m_fidx + 1) & 1)),
        m_pipeline->Source(static_cast<uint32_t>(m_fidx & 1)),
        m_contentClass);
    // One ring write per real frame: a per-slot group only advances the
    // frame index once its last slot has been generated.
    if (groupEnd)
        ++m_fidx;
    return NVSDK_NGX_Result_Success;
}

void LsfgBackend::Shutdown()
{
    MFG_LOG_INFO("LsfgBackend shutdown after %llu evaluate calls, "
        "%llu generated groups, %llu blend fallbacks, %llu re-primes",
        m_calls, m_generations, m_fallbacks, m_resets);
    if (m_groups != 0)
        MFG_LOG_INFO("lsfg: per-slot groups=%llu short=%llu (slots the host "
            "never asked for)", m_groups, m_shortGroups);
    DumpDrain(true);
    m_ui.Release();
    m_uiFailed = false;
    m_fidx = 0;
    m_retired.clear();
    m_pipeline = std::make_unique<lsfg::Pipeline>();
    m_pipelineReady = false;
    m_pipelineW = 0;
    m_pipelineH = 0;
    m_pipelineSlices = 0;
    m_pipelineFlow = 0;
    m_pipelineFormat = DXGI_FORMAT_UNKNOWN;
    m_contentClass = 0;
    m_device = nullptr;
    m_temporalLogged = false;
    m_previewLogged = false;
    m_previewAbsentLogged = 0;
    m_uiTagLogged = false;
    m_uiMismatchLogged = false;
}
} // namespace mfg
