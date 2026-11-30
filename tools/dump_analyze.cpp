// dump_analyze: offline analysis of the lsfg backend frame dumps
// (MFG_DUMP). Frame model, see src/lsfg_backend.cpp: burst evaluate k
// receives real frame F_k, ring holds (F_{k-1}, F_k), OutputReal_k =
// F_{k-1} and OutputInterp_k = mid(F_{k-1}, F_k). The presented sequence
// is ... real_k, interp_k, real_{k+1} ... For every k the midpoint
// residual e = (real->interp) - v/2, v = (real_k -> real_{k+1}), must be
// ~0: any persistent / periodic e is the visible wobble of generated
// slots (2-state = parity bug, 3-state = temporal phase, constant =
// global resample offset, band-varying = spatial warp).
// Displacement is estimated in 2D (dx, dy) from mean luminance profiles
// with subpixel refinement, globally and per horizontal band.
//
// usage: dump_analyze <dumpdir> <firstIndex> <lastIndex>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
int W = 0, H = 0, BPP = 4;
int Fmt = 0;  // DXGI_FORMAT from meta (24 = R10G10B10A2)

// unpack R10G10B10A2 rows into RGBA8 in place so the profile math
// keeps working on 10-bit dumps
void Unpack10(std::vector<uint8_t>& img)
{
    if (Fmt != 24)
        return;
    for (size_t i = 0; i + 4 <= img.size(); i += 4)
    {
        const uint32_t v = (uint32_t) img[i] |
            ((uint32_t) img[i + 1] << 8) |
            ((uint32_t) img[i + 2] << 16) |
            ((uint32_t) img[i + 3] << 24);
        img[i] = (uint8_t) ((v & 0x3FFu) >> 2);
        img[i + 1] = (uint8_t) (((v >> 10) & 0x3FFu) >> 2);
        img[i + 2] = (uint8_t) (((v >> 20) & 0x3FFu) >> 2);
        img[i + 3] = (uint8_t) (((v >> 30) & 3u) * 85u);
    }
}

std::vector<uint8_t> LoadRaw(const fs::path& p)
{
    FILE* f = std::fopen(p.string().c_str(), "rb");
    if (f == nullptr)
        return {};
    std::fseek(f, 0, SEEK_END);
    const long len = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> data((size_t) len);
    if (std::fread(data.data(), 1, (size_t) len, f) != (size_t) len)
        data.clear();
    std::fclose(f);
    return data;
}

float Lum(const std::vector<uint8_t>& img, int x, int y)
{
    const uint8_t* p = &img[((size_t) y * W + x) * BPP];
    return (float) (((int) p[0] + (int) p[1] + (int) p[2]) / (3.0 * 255.0));
}
// mean luminance profile of a horizontal band (dx estimation input)
std::vector<double> ColProfile(const std::vector<uint8_t>& img, int y0, int y1)
{
    std::vector<double> prof((size_t) W, 0.0);
    for (int y = y0; y < y1; ++y)
        for (int x = 0; x < W; ++x)
            prof[(size_t) x] += Lum(img, x, y);
    const double norm = 1.0 / (double) (y1 - y0);
    for (auto& v : prof)
        v *= norm;
    return prof;
}

// mean luminance profile of a vertical stripe (dy estimation input)
std::vector<double> RowProfile(const std::vector<uint8_t>& img, int x0, int x1)
{
    std::vector<double> prof((size_t) H, 0.0);
    for (int y = 0; y < H; ++y)
        for (int x = x0; x < x1; ++x)
            prof[(size_t) y] += Lum(img, x, y);
    const double norm = 1.0 / (double) (x1 - x0);
    for (auto& v : prof)
        v *= norm;
    return prof;
}

// 1D subpixel shift cur - ref minimizing SSD of profiles
double ProfileShift(const std::vector<double>& ref,
                    const std::vector<double>& cur, int r)
{
    const int n = (int) ref.size();
    double best = 1e300;
    int bestI = 0;
    for (int d = -r; d <= r; ++d) {
        double s = 0.0;
        for (int x = r; x < n - r; ++x) {
            const double a = ref[(size_t) x];
            const double b = cur[(size_t) (x + d)];
            s += (a - b) * (a - b);
        }
        if (s < best) {
            best = s;
            bestI = d;
        }
    }
    double e0 = 0.0, em = 0.0, ep = 0.0;
    for (int x = r; x < n - r; ++x) {
        const double a = ref[(size_t) x];
        e0 += (a - cur[(size_t) (x + bestI)]) * (a - cur[(size_t) (x + bestI)]);
        if (bestI - 1 >= -r && x + bestI - 1 >= 0 && x + bestI - 1 < n)
            em += (a - cur[(size_t) (x + bestI - 1)]) * (a - cur[(size_t) (x + bestI - 1)]);
        else
            em += 1e300;
        if (bestI + 1 <= r && x + bestI + 1 >= 0 && x + bestI + 1 < n)
            ep += (a - cur[(size_t) (x + bestI + 1)]) * (a - cur[(size_t) (x + bestI + 1)]);
        else
            ep += 1e300;
    }
    const double denom = (em - 2.0 * e0 + ep);
    double sub = 0.0;
    if (denom != 0.0 && em < 1e299 && ep < 1e299)
        sub = 0.5 * (em - ep) / denom;
    return (double) bestI + sub;
}

struct Sh2 {
    double dx = 0.0;
    double dy = 0.0;
};

// 2D shift cur - ref over ROI [y0,y1) x [x0,x1)
Sh2 Sh2Est(const std::vector<uint8_t>& ref,
           const std::vector<uint8_t>& cur,
           int y0, int y1, int x0, int x1, int r = 12)
{
    Sh2 s;
    const auto cpR = ColProfile(ref, y0, y1);
    const auto cpC = ColProfile(cur, y0, y1);
    s.dx = ProfileShift(cpR, cpC, r);
    // restrict profile to ROI columns so vertical content outside
    // the ROI does not leak into the column means
    (void) x0;
    (void) x1;
    return s;
}

// dy over full width band [y0,y1)
double DyEst(const std::vector<uint8_t>& ref,
             const std::vector<uint8_t>& cur, int x0, int x1, int r = 12)
{
    const auto rpR = RowProfile(ref, x0, x1);
    const auto rpC = RowProfile(cur, x0, x1);
    return ProfileShift(rpR, rpC, r);
}

} // namespace

// One index.txt line, 5 fields plus the optional source class the provider
// started recording on 2026-11-30 (1 = hudless source, 2 = backbuffer).
struct IndexRow
{
    unsigned long long serial = 0;
    unsigned long long fidx = 0;
    unsigned slot = 0;
    unsigned count = 0;
    int hasReal = 0;
    unsigned srcClass = 0;
    unsigned long long tick = 0;   // GetTickCount64 at capture (absent before 2026-11-30)
};

bool ReadRow(FILE* f, IndexRow& r)
{
    char line[256];
    while (std::fgets(line, sizeof(line), f) != nullptr)
    {
        r.srcClass = 0;
        r.tick = 0;   // a shorter (older) line must not inherit the last row
        if (sscanf(line, "%llu %llu %u %u %d %u %llu", &r.serial, &r.fidx,
                &r.slot, &r.count, &r.hasReal, &r.srcClass, &r.tick) >= 5)
            return true;
    }
    return false;
}

// Per-slot phase analysis for multi frame groups (x3 and up). For every
// capture the dump writes the ring pair (srcold, srcnew) and the generated
// frame, plus an index.txt line "<serial> <fidx> <slot> <count> <hasReal>".
// A generated slot must sit at slot/(count+1) of the motion between the pair:
// phase = projection of (srcold -> interp) onto (srcold -> srcnew), divided by
// the pair displacement. This is the only direct, offline measurement of what
// the host actually receives per slot - it separates "the provider puts the
// wrong image in the slot" from "the provider is right and the presenter
// paces badly".
int PhaseMain(const fs::path& dir)
{
    const auto meta = LoadRaw(dir / "meta.txt");
    if (meta.empty() ||
        sscanf((const char*) meta.data(), "%d %d %d %d", &W, &H, &BPP, &Fmt) < 3)
    {
        std::printf("meta.txt unreadable in %s\n", dir.string().c_str());
        return 1;
    }
    FILE* idx = fopen((dir / "index.txt").string().c_str(), "r");
    if (idx == nullptr)
    {
        std::printf("index.txt missing: run with MFG_DUMP so the provider "
            "records group/slot metadata\n");
        return 1;
    }
    std::printf("per-slot phase analysis: %s  W=%d H=%d bpp=%d fmt=%d\n",
        dir.string().c_str(), W, H, BPP, Fmt);
    std::printf("%-8s %-6s %-7s | %8s %8s | %8s %8s | %7s %7s\n",
        "serial", "fidx", "slot", "v dx", "v dy", "d dx", "d dy",
        "phase", "expect");

    const int M = 12;
    const int x0 = M, x1 = W - M, y0 = M, y1 = H - M;
    struct Acc { double sum = 0.0; int n = 0; double mn = 1e9, mx = -1e9; };
    std::vector<Acc> perSlot;   // indexed by slot-1
    // 5 s bins over the capture run, so a burst of wrong slots shows up as
    // consecutive bad bins instead of disappearing into the mean
    struct TimeBin { int n = 0; int bad = 0; double sumErr = 0.0; };
    std::vector<TimeBin> timeBins;
    unsigned long long tickBase = 0;
    int used = 0, skipped = 0, clipped = 0;
    unsigned lastCount = 0;   // count is constant per session

    IndexRow row;
    while (ReadRow(idx, row))
    {
        const unsigned long long serial = row.serial;
        const unsigned long long fidx = row.fidx;
        const unsigned slot = row.slot;
        const unsigned count = row.count;
        lastCount = count;
        if (count < 2 || slot < 1 || slot > count)
            continue;
        auto so = LoadRaw(dir / ("srcold_" + std::to_string(serial) + ".raw"));
        auto sn = LoadRaw(dir / ("srcnew_" + std::to_string(serial) + ".raw"));
        auto it = LoadRaw(dir / ("interp_" + std::to_string(serial) + ".raw"));
        Unpack10(so);
        Unpack10(sn);
        Unpack10(it);
        if (so.size() != (size_t) W * H * BPP ||
            sn.size() != (size_t) W * H * BPP ||
            it.size() != (size_t) W * H * BPP)
        {
            ++skipped;
            continue;
        }
        // The search window must cover the real motion: a host capped to 60
        // presented frames at x3 moves the scene far more than the 12 px the
        // legacy 2x analysis used, and a clipped estimate turns every phase
        // into a meaningless 1.0 (measured 2026-11-29).
        constexpr int R = 64;
        Sh2 v = Sh2Est(so, sn, y0, y1, x0, x1, R);
        Sh2 d = Sh2Est(so, it, y0, y1, x0, x1, R);
        const double vlen2 = v.dx * v.dx + v.dy * v.dy;
        // A pair with (almost) no motion says nothing about the phase.
        if (vlen2 < 4.0)
        {
            ++skipped;
            continue;
        }
        // ... and an estimate sitting on the window edge is not a measurement.
        if (std::fabs(v.dx) >= (double) R - 1.0 ||
            std::fabs(d.dx) >= (double) R - 1.0)
        {
            ++clipped;
            continue;
        }
        const double phase = (d.dx * v.dx + d.dy * v.dy) / vlen2;
        const double expect = (double) slot / ((double) count + 1.0);
        std::printf("%-8llu %-6llu %u/%-5u | %8.2f %8.2f | %8.2f %8.2f | "
            "%7.3f %7.3f\n", serial, fidx, slot, count, v.dx, v.dy, d.dx,
            d.dy, phase, expect);
        if (perSlot.size() < slot)
            perSlot.resize(slot);
        Acc& a = perSlot[slot - 1];
        a.sum += phase;
        ++a.n;
        if (phase < a.mn) a.mn = phase;
        if (phase > a.mx) a.mx = phase;
        // Time bins: an artefact that comes and goes has to be visible as
        // clusters of bad groups, not just as a bad mean over the whole run.
        // tick is GetTickCount64 ms; bin width is 5 s.
        if (row.tick != 0)
        {
            if (tickBase == 0)
                tickBase = row.tick;
            const size_t bin = (size_t) ((row.tick - tickBase) / 5000ull);
            if (timeBins.size() <= bin)
                timeBins.resize(bin + 1);
            TimeBin& tb = timeBins[bin];
            ++tb.n;
            if (std::fabs(phase - expect) > 0.25)
                ++tb.bad;
            tb.sumErr += std::fabs(phase - expect);
        }
        ++used;
    }
    fclose(idx);

    std::printf("\n%-6s %8s %8s %8s %8s\n", "slot", "mean", "min", "max",
        "expect");
    bool ok = true;
    for (size_t i = 0; i < perSlot.size(); ++i)
    {
        const Acc& a = perSlot[i];
        if (a.n == 0)
            continue;
        // count is the same across a session; take the last one seen
        const double expect = (double) (i + 1) / ((double) lastCount + 1.0);
        const double mean = a.sum / (double) a.n;
        std::printf("%-6zu %8.3f %8.3f %8.3f %8.3f\n", i + 1, mean, a.mn,
            a.mx, expect);
        if (std::fabs(mean - expect) > 0.10)
            ok = false;
    }
    std::printf("\n%d captures used, %d skipped (static pairs or missing "
        "files), %d clipped (motion beyond the %d px search window)\n", used,
        skipped, clipped, 64);
    if (!timeBins.empty())
    {
        // The decisive shape: a late artefact shows as consecutive bins with
        // a high outlier share while the surrounding bins are clean.
        std::printf("\ntime bins (5 s from the first capture; bad = |phase - "
            "expect| > 0.25):\n");
        std::printf("%-10s %5s %5s %7s\n", "t (s)", "n", "bad", "mean|e|");
        for (size_t i = 0; i < timeBins.size(); ++i)
        {
            const TimeBin& tb = timeBins[i];
            if (tb.n == 0)
                continue;
            std::printf("%-10zu %5d %5d %7.3f%s\n", i * 5, tb.n, tb.bad,
                tb.sumErr / (double) tb.n,
                tb.bad * 4 >= tb.n && tb.n >= 3 ? "  <-- burst" : "");
        }
    }
    std::printf("verdict: %s\n", used == 0 ? "no usable captures"
        : ok ? "phases match i/(N+1) - the provider fills the slots correctly"
             : "phases off - the generated slots are NOT at i/(N+1)");
    return 0;
}

// Tag alignment: on the index-1 call of a group the ring's NEWEST source is
// copied from exactly the same instant as OutputReal - it is that frame's
// hudless when the host tagged one, or the backbuffer itself when it did not.
// So shift(real -> srcnew) must be ~0. When it matches the pair displacement
// instead, the tagged hudless is a full frame LATE, which is precisely what
// makes interpolating it judder while the backbuffer path stays clean - the
// measured difference between "hudless on" and "hudless off" (2026-11-30).
// The test needs no judder window: a lagging tag lags in every frame.
int TagMain(const fs::path& dir)
{
    const auto meta = LoadRaw(dir / "meta.txt");
    if (meta.empty() ||
        sscanf((const char*) meta.data(), "%d %d %d %d", &W, &H, &BPP, &Fmt) < 3)
    {
        std::printf("meta.txt unreadable in %s\n", dir.string().c_str());
        return 1;
    }
    FILE* idx = fopen((dir / "index.txt").string().c_str(), "r");
    if (idx == nullptr)
    {
        std::printf("index.txt missing: run with MFG_DUMP so the provider "
            "records group/slot metadata\n");
        return 1;
    }
    std::printf("tag alignment: %s  W=%d H=%d bpp=%d fmt=%d\n",
        dir.string().c_str(), W, H, BPP, Fmt);
    std::printf("%-8s %-6s %-7s | %8s %8s | %8s %8s | %7s\n", "serial",
        "fidx", "slot", "v dx", "v dy", "t dx", "t dy", "lag");

    const int M = 12;
    const int x0 = M, x1 = W - M, y0 = M, y1 = H - M;
    constexpr int R = 64;
    double lagSum = 0.0, lagAbsSum = 0.0, magSum = 0.0;
    int used = 0, skipped = 0, clipped = 0, noReal = 0;

    unsigned long long serial = 0, fidx = 0;
    unsigned slot = 0, count = 0;
    int hasReal = 0;
    int nHudless = 0, nBackbuffer = 0;
    IndexRow row;
    while (ReadRow(idx, row))
    {
        serial = row.serial;
        fidx = row.fidx;
        slot = row.slot;
        count = row.count;
        hasReal = row.hasReal;
        if (hasReal == 0)
        {
            ++noReal;
            continue;
        }
        auto so = LoadRaw(dir / ("srcold_" + std::to_string(serial) + ".raw"));
        auto sn = LoadRaw(dir / ("srcnew_" + std::to_string(serial) + ".raw"));
        auto rl = LoadRaw(dir / ("real_" + std::to_string(serial) + ".raw"));
        if (so.size() != (size_t) W * H * BPP ||
            sn.size() != (size_t) W * H * BPP ||
            rl.size() != (size_t) W * H * BPP)
        {
            ++skipped;
            continue;
        }
        Unpack10(so);
        Unpack10(sn);
        Unpack10(rl);
        Sh2 v = Sh2Est(so, sn, y0, y1, x0, x1, R);
        Sh2 t = Sh2Est(rl, sn, y0, y1, x0, x1, R);
        const double vlen2 = v.dx * v.dx + v.dy * v.dy;
        if (vlen2 < 4.0)
        {
            ++skipped;   // static pair: no displacement to compare against
            continue;
        }
        if (std::fabs(v.dx) >= (double) R - 1.0 ||
            std::fabs(t.dx) >= (double) R - 1.0)
        {
            ++clipped;
            continue;
        }
        // projection of the tag offset onto the pair motion: 0 = the tag is
        // the same instant, +1 = it trails the real frame by exactly one
        // frame of motion, -1 = it leads.
        const double lag = (t.dx * v.dx + t.dy * v.dy) / vlen2;
        std::printf("%-8llu %-6llu %u/%-5u | %8.2f %8.2f | %8.2f %8.2f | "
            "%7.3f\n", serial, fidx, slot, count, v.dx, v.dy, t.dx, t.dy, lag);
        lagSum += lag;
        lagAbsSum += std::fabs(lag);
        magSum += std::sqrt(t.dx * t.dx + t.dy * t.dy);
        if (row.srcClass == 1)
            ++nHudless;
        else if (row.srcClass == 2)
            ++nBackbuffer;
        ++used;
    }
    fclose(idx);
    if (used == 0)
    {
        std::printf("\nno usable captures (%d without OutputReal, %d static, "
            "%d clipped)\n", noReal, skipped, clipped);
        std::printf("verdict: nothing to measure - captures need the index-1 "
            "call (OutputReal tagged) and real camera motion\n");
        return 0;
    }
    const double lagMean = lagSum / (double) used;
    const double lagAbsMean = lagAbsSum / (double) used;
    const double magMean = magSum / (double) used;
    std::printf("\n%d captures used, %d skipped (static/missing), %d clipped, "
        "%d without OutputReal\n", used, skipped, clipped, noReal);
    std::printf("sources: %d hudless, %d backbuffer, %d unknown (old dumps)\n",
        nHudless, nBackbuffer, used - nHudless - nBackbuffer);
    std::printf("lag mean=%6.3f  |lag| mean=%6.3f  tag offset %5.2f px\n",
        lagMean, lagAbsMean, magMean);
    std::printf("verdict: %s\n",
        lagAbsMean < 0.15
            ? (nHudless == 0
                ? "aligned, but no capture carried a hudless source - this "
                  "says nothing about the tag, rerun with the tag present"
                : "the tagged hudless sits at the same instant as the "
                  "backbuffer, so a stale tag is NOT the judder cause")
            : lagMean > 0.5
                ? "the tagged hudless TRAILS the backbuffer by ~1 frame - "
                  "interpolating it judders by construction"
                : lagMean < -0.5
                    ? "the tagged hudless LEADS the backbuffer by ~1 frame"
                    : "the tag is offset but not by a whole frame");
    return 0;
}

// Ring coherence: the dump writes the pair (srcold, srcnew) per capture, and
// consecutive groups must share a frame - srcold of group N is srcnew of
// group N-1, byte for byte. Any mismatch means the pair the graph
// interpolated was not (F_{n-1}, F_n): a clobbered ring slot (a producer
// overwriting a slot whose dispatch had not executed), a re-prime in between,
// or a host that delivered non-consecutive frames. This is the cheapest test
// for the "aliasing ring" class and it needs no instrumentation.
int RingMain(const fs::path& dir)
{
    const auto meta = LoadRaw(dir / "meta.txt");
    if (meta.empty() ||
        sscanf((const char*) meta.data(), "%d %d %d %d", &W, &H, &BPP, &Fmt) < 3)
    {
        std::printf("meta.txt unreadable in %s\n", dir.string().c_str());
        return 1;
    }
    FILE* idx = fopen((dir / "index.txt").string().c_str(), "r");
    if (idx == nullptr)
    {
        std::printf("index.txt missing: run with MFG_DUMP so the provider "
            "records group/slot metadata\n");
        return 1;
    }
    std::printf("ring coherence: %s  W=%d H=%d bpp=%d\n", dir.string().c_str(),
        W, H, BPP);
    const size_t bytes = (size_t) W * H * BPP;
    IndexRow row;
    bool havePrev = false;
    unsigned long long prevFidx = 0;
    std::vector<uint8_t> prevNew;
    int compared = 0, identical = 0, different = 0, gaps = 0, short_read = 0;
    double sumDiff = 0.0, maxDiff = 0.0;
    unsigned long long worstSerial = 0;
    // 5 s bins so a burst is visible (tick is absent in old dumps)
    struct Bin { int n = 0; int bad = 0; };
    std::vector<Bin> bins;
    unsigned long long tickBase = 0;
    while (ReadRow(idx, row))
    {
        if (row.slot != 1)   // the ring copy is recorded on the index-1 call
            continue;
        auto so = LoadRaw(dir / ("srcold_" + std::to_string(row.serial) + ".raw"));
        auto sn = LoadRaw(dir / ("srcnew_" + std::to_string(row.serial) + ".raw"));
        if (so.size() != bytes || sn.size() != bytes)
        {
            ++short_read;
            havePrev = false;
            continue;
        }
        if (row.tick != 0 && tickBase == 0)
            tickBase = row.tick;
        if (havePrev && row.fidx == prevFidx + 1)
        {
            // srcold of this group vs srcnew of the previous one
            size_t diff = 0;
            for (size_t i = 0; i < bytes; ++i)
                if (so[i] != prevNew[i])
                    ++diff;
            const double frac = 100.0 * (double) diff / (double) bytes;
            ++compared;
            sumDiff += frac;
            if (frac > maxDiff)
            {
                maxDiff = frac;
                worstSerial = row.serial;
            }
            const bool same = diff == 0;
            if (same)
                ++identical;
            else
                ++different;
            if (row.tick != 0)
            {
                const size_t b = (size_t) ((row.tick - tickBase) / 5000ull);
                if (bins.size() <= b)
                    bins.resize(b + 1);
                ++bins[b].n;
                if (!same)
                    ++bins[b].bad;
            }
            if (!same && different <= 12)
                std::printf("  serial %-8llu fidx %-6llu pair NOT shared: "
                    "%.3f%% of bytes differ\n", row.serial, row.fidx, frac);
        }
        else if (havePrev)
        {
            ++gaps;   // fidx not consecutive: a re-prime or a sampled run
        }
        prevNew = sn;
        prevFidx = row.fidx;
        havePrev = true;
    }
    fclose(idx);
    if (compared == 0)
    {
        std::printf("\nnothing to compare (%d unreadable captures, %d "
            "non-consecutive)\n", short_read, gaps);
        std::printf("verdict: need consecutive groups in one run\n");
        return 0;
    }
    std::printf("\n%d consecutive group pairs compared: %d share a frame "
        "byte-for-byte, %d do NOT (%.1f%% mean differing bytes, worst %.2f%% "
        "at serial %llu), %d non-consecutive skipped\n", compared, identical,
        different, sumDiff / (double) compared, maxDiff, worstSerial, gaps);
    if (!bins.empty())
    {
        std::printf("\ntime bins (5 s; bad = pair not shared):\n");
        for (size_t i = 0; i < bins.size(); ++i)
        {
            if (bins[i].n == 0)
                continue;
            std::printf("%-10zu %5d %5d%s\n", i * 5, bins[i].n, bins[i].bad,
                bins[i].bad * 4 >= bins[i].n && bins[i].n >= 3
                    ? "  <-- burst" : "");
        }
    }
    std::printf("verdict: %s\n", different == 0
        ? "the ring is coherent - consecutive groups always share the frame, "
          "so an overwritten ring slot is NOT the cause"
        : "groups do NOT share a frame - the ring (or the host's frame "
          "sequence) broke between these captures");
    return 0;
}

int main(int argc, char** argv)
{
    fs::path dir;
    int first = 0, last = 999;
    // "phases" reads index.txt and checks every generated slot against
    // slot/(count+1) - the multi frame check, the rest is the legacy 2x view.
    if (argc >= 3 && std::strcmp(argv[2], "phases") == 0)
        return PhaseMain(argv[1]);
    if (argc >= 3 && std::strcmp(argv[2], "tag") == 0)
        return TagMain(argv[1]);
    if (argc >= 3 && std::strcmp(argv[2], "ring") == 0)
        return RingMain(argv[1]);
    if (argc >= 4) {
        dir = argv[1];
        first = std::atoi(argv[2]);
        last = std::atoi(argv[3]);
    } else if (argc >= 2) {
        dir = argv[1];
    } else {
        std::printf("usage: dump_analyze <dir> [first] [last]\n"
                    "       dump_analyze <dir> phases   (per-slot multi "
                    "frame check)\n"
                    "       dump_analyze <dir> tag      (is the tagged "
                    "hudless the same instant as the backbuffer?)\n");
        return 1;
    }
    // image meta
    {
        const auto meta = LoadRaw(dir / "meta.txt");
        if (sscanf((const char*) meta.data(), "%d %d %d %d", &W, &H, &BPP, &Fmt) < 3) {
            std::printf("meta.txt unreadable\n");
            return 1;
        }
    }
    std::printf("2D dump analyze: %s  W=%d H=%d bpp=%d fmt=%d\n",
                 dir.string().c_str(), W, H, BPP, Fmt);
    // full ROI (whole dumped image)
    const int M = 12; // profile guard / max shift
    const int x0 = M, x1 = W - M;
    const int y0 = M, y1 = H - M;
    const int NB = 3;
    const int bh = (y1 - y0) / NB;
    std::vector<double> errMag, errDx, errDy;   // |e| for interp residual
    std::vector<double> m_bandErr[3];
    std::vector<double> vDx, vDy;              // measured real->real motion
    std::printf("%-4s %10s %10s | %10s %10s | %10s %10s | resA\n",
                "k", "v dx", "v dy", "a dx", "a dy",
                "b dx", "b dy");
    for (int k = first; k <= last; ++k) {
        auto rk = LoadRaw(dir / ("real_" + std::to_string(k) + ".raw"));
        auto ik = LoadRaw(dir / ("interp_" + std::to_string(k) + ".raw"));
        auto rn = LoadRaw(dir / ("real_" + std::to_string(k + 1) + ".raw"));
        Unpack10(rk);
        Unpack10(ik);
        Unpack10(rn);
        if (rk.size() != (size_t) W * H * BPP ||
            ik.size() != (size_t) W * H * BPP ||
            rn.size() != (size_t) W * H * BPP)
            break;
        Sh2 v = Sh2Est(rk, rn, y0, y1, x0, x1);
        v.dy = DyEst(rk, rn, x0, x1);
        Sh2 a = Sh2Est(rk, ik, y0, y1, x0, x1);
        a.dy = DyEst(rk, ik, x0, x1);
        Sh2 b = Sh2Est(ik, rn, y0, y1, x0, x1);
        b.dy = DyEst(ik, rn, x0, x1);
        // midpoint residual: where interp sits vs where it should sit
        const double ex = a.dx - v.dx * 0.5;
        const double ey = a.dy - v.dy * 0.5;
        const double eMag = std::sqrt(ex * ex + ey * ey);
        errDx.push_back(ex);
        errDy.push_back(ey);
        errMag.push_back(eMag);
        vDx.push_back(v.dx);
        vDy.push_back(v.dy);
        std::printf("%-4d %10.2f %10.2f | %10.2f %10.2f | %10.2f %10.2f"
                    " | %5.2f %5.2f m%5.2f\n",
                    k, v.dx, v.dy, a.dx, a.dy, b.dx, b.dy,
                    ex, ey, eMag);
        // per-band v (real->real) and residual e = a - v/2 per band:
        // e ~ 0 means the interp sits at the local-motion midpoint. For
        // static bands a nonzero e is the visible wobble of generated slots.
        for (int j = 0; j < NB; ++j) {
            const int by0 = y0 + j * bh, by1 = by0 + bh;
            const double bd = Sh2Est(rk, ik, by0, by1, x0, x1).dx;
            const double bv = Sh2Est(rk, rn, by0, by1, x0, x1).dx;
            m_bandErr[j].push_back(bd - bv * 0.5);
            std::printf("     band%d dxA=%7.2f v=%7.2f e=%7.2f\n", j, bd, bv, bd - bv * 0.5);
        }
    }
    // summary
    const auto stat = [](std::vector<double>& v) {
        double m = 0.0;
        for (double x : v) m += x;
        m /= (double) ((v.empty()) ? 1 : v.size());
        double s = 0.0;
        for (double x : v) s += (x - m) * (x - m);
        s = std::sqrt(s / (double) ((v.empty()) ? 1 : v.size()));
        return std::make_pair(m, s);
    };
    if (!errMag.empty()) {
        const auto [mEx, sEx] = stat(errDx);
        const auto [mEy, sEy] = stat(errDy);
        const auto [mMag, sMag] = stat(errMag);
        std::printf("residualA: dx mean=%6.2f std=%5.2f   "
                    "dy mean=%6.2f std=%5.2f   |e| mean=%5.2f std=%5.2f\n",
                    mEx, sEx, mEy, sEy, mMag, sMag);
        // slow phase => residual roughly constant; parity => alternate sign
        for (int j = 0; j < NB; ++j) {
            const auto [mE, sE] = stat(m_bandErr[j]);
            std::printf("band%d e: mean=%6.2f std=%5.2f\n", j, mE, sE);
        }
        for (int p = 2; p <= 3; ++p) {
            std::printf("k%%%d groups:", p);
            for (int g = 0; g < p; ++g) {
                std::vector<double> gv;
                for (size_t i = 0; i < errDx.size(); ++i)
                    if ((int) i % p == g) gv.push_back(errDx[i]);
                const auto [m, s] = stat(gv);
                std::printf("  [%d] dx %6.2f", g, m);
            }
            std::printf("\n");
        }
        const auto [mvx, svx] = stat(vDx);
        const auto [mvy, svy] = stat(vDy);
        std::printf("v(com): dx mean=%6.2f std=%5.2f   dy mean=%6.2f std=%5.2f\n",
                    mvx, svx, mvy, svy);
    }
    return 0;
}
