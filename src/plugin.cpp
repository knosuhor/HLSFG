// OptiScaler plugin API integration: settings tab under PLUGINS in the
// OptiScaler menu, persisted in the [Plugin.<folder name>] section of
// OptiScaler.ini. OptiScaler calls OptiPluginInit right after loading our
// dll from custom/<name>/dlssg, before it queries PopulateParameters, so
// values saved here are already visible to the NGX surface.
#include "../include/optiscaler_plugin.h"

#include "log.h"
#include "mfg_state.h"

namespace
{
const OptiPluginApi* g_api = nullptr;
OptiPlugin* g_plugin = nullptr;

void Draw(void* /*userData*/)
{
    const OptiPluginApi* api = g_api;
    OptiPlugin* plugin = g_plugin;

    // Settings are persisted the moment a control changes. The old
    // ItemDeactivatedAfterEdit() gate only fires for text/slider edits: a
    // checkbox or combo never triggered it, so those toggles looked saved in
    // the panel and silently reverted on the next launch (measured: the
    // temporal mask came back checked after being switched off).
    auto persist = [&]() {
        api->SetInt(plugin, "Multiplier", mfg::g_settings.multiplier.load());
        api->SetInt(plugin, "Flow", mfg::g_settings.lsFlow.load());
        api->SetBool(plugin, "FileLog", mfg::g_settings.fileLog.load());
        api->SetBool(plugin, "UiComposite", mfg::g_settings.uiComposite.load());
        api->SetBool(plugin, "TemporalUi", mfg::g_settings.temporalUi.load());
        // InputPreview is intentionally not written: it is session only.
        // UiCutoff stays internal (tunable via the ini key only, default 2).
        api->SaveSettings(plugin);
        if (OPTI_API_HAS(api, Log))
            api->Log(plugin, OptiLog_Info, "HLSFG provider settings saved");
    };

    api->Section("Options");
    api->TextDisabled("The FG multiplier lives in the FrameGen tab. 2x is the default and the "
                      "only cadence that stays anchored; x3-x6 exists behind the ini key "
                      "ReportedMaxFrames (1..5) and Dynamic MFG needs it too.");

    // Same unit Lossless Scaling uses for its own slider: the flow pyramid is
    // built at this fraction of the rendered resolution.
    const char* flowModes[] = { "100% (1/1)", "50% (1/2)", "33% (1/3)",
                                "25% (1/4)" };
    bool flowDisabled[] = { false, false, false, false };
    int flowSel = mfg::g_settings.lsFlow.load() - 1;
    if (flowSel < 0 || flowSel > 3)
        flowSel = 1;
    if (api->Combo("Flow scale##mfg", &flowSel, flowModes, 4, flowDisabled))
    {
        mfg::g_settings.lsFlow.store(flowSel + 1);
        persist();
    }
    api->ItemTooltip("Resolution of the optical flow pyramid the LSFG graph runs on, as a "
                     "fraction of the frame. 100% = best motion detail and the most "
                     "expensive, 50% = the balanced default, 25% = cheapest and the least "
                     "stable on thin structures. It is the only quality knob specific to the "
                     "LSFG backend (OptiScaler has no counterpart). Applies immediately: the "
                     "graph is rebuilt on the next frame, which costs one duplicated frame.");

    bool uiComposite = mfg::g_settings.uiComposite.load();
    if (api->Checkbox("UI recomposition (hudless)##mfg", &uiComposite))
    {
        mfg::g_settings.uiComposite.store(uiComposite);
        persist();
    }
    api->ItemTooltip("On: the HUD-less capture feeds the graph and UI pixels are taken from "
                     "the real frame, so the HUD stays sharp instead of being interpolated "
                     "with the world. Off: no UI input is consumed at all and the presented "
                     "frame is interpolated (HUD included, slightly warped in motion) - the "
                     "same pipeline as Advanced -> DisableHudless, so either switch does the "
                     "job. Requires a HUDLess tag; without one the pass stays inactive.");

    bool temporalUi = mfg::g_settings.temporalUi.load();
    if (api->Checkbox("Temporal UI mask (experimental)##mfg", &temporalUi))
    {
        mfg::g_settings.temporalUi.store(temporalUi);
        persist();
    }
    api->ItemTooltip("Applies only when no HUDLess capture is tagged: pixels that did "
                     "not change between real frames are taken sharp from the current "
                     "frame instead of being interpolated. The per-pixel threshold has "
                     "no temporal state, so it can introduce judder in low-contrast "
                     "motion; uncheck for pure interpolation (HUD slightly warped "
                     "during camera motion).");

    api->Section("Input inspection");
    const char* previewModes[] = { "Off", "HUDLess", "Detected UI" };
    bool previewDisabled[] = { false, false, false };
    int previewSel = mfg::g_settings.inputPreview.load();
    if (previewSel < 0 || previewSel > 2)
        previewSel = 0;
    if (api->Combo("Input preview##mfg", &previewSel, previewModes, 3, previewDisabled))
        mfg::g_settings.inputPreview.store(previewSel);
    api->ItemTooltip("Writes the selected diagnostic to both frame generation outputs, "
                     "bypassing LSFG entirely, every frame - session only, never saved. "
                     "HUDLess: the tagged capture exactly as the host delivers it (no HUD "
                     "if the game tags it properly). Detected UI: the pixels the composite "
                     "takes from the real frame, everything else black - the UI layer as far "
                     "as this host lets us recover it (the D3D12 path never receives a UI "
                     "Color+Alpha tag, so there is no real alpha). Needs a HUDLess tag. "
                     "Applies instantly.");

    bool fileLog = mfg::g_settings.fileLog.load();
    if (api->Checkbox("Write hlsfg.log##mfg", &fileLog))
    {
        mfg::g_settings.fileLog.store(fileLog);
        persist();
    }
}
} // namespace

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin)
{
    if (api == nullptr || plugin == nullptr)
        return false;

    // OptiPluginInit runs before the NGX surface; initialise logging here so
    // the earliest lines are not dropped.
    mfg::log::InitFromAddress(reinterpret_cast<const void*>(&OptiPluginInit));

    g_api = api;
    g_plugin = plugin;

    // The multiplier is only reported as DLSSG.MultiFrameCountMax; with an
    // nvngx replacement active OptiScaler overrides it with the FrameGen
    // tab value, so it is not duplicated in this tab. The LS flow scale
    // is provider-specific: pinned when the tab slider saved a value,
    // else it tracks the multiplier (2x = 1/2, 4x = 1/4), which measured
    // best in sessions.
    const int multiplier = api->GetInt(plugin, "Multiplier", 2);
    mfg::g_settings.multiplier.store(multiplier);
    const int flow = api->GetInt(plugin, "Flow", 0);
    mfg::g_settings.lsFlow.store(flow > 0 ? flow : multiplier);
    mfg::g_settings.fileLog.store(api->GetBool(plugin, "FileLog", true));
    mfg::g_settings.uiComposite.store(api->GetBool(plugin, "UiComposite", true));
    mfg::g_settings.temporalUi.store(api->GetBool(plugin, "TemporalUi", false));
    // The input preview is a live diagnostic, not a setting: a persisted
    // value silently replaces the whole picture on the next launch (measured:
    // an old InputPreview=3 showed the raw hudless everywhere, which reads as
    // "frame generation broke"). It always starts off and is never saved.
    mfg::g_settings.inputPreview.store(0);
    mfg::g_settings.uiCutoff.store(api->GetInt(plugin, "UiCutoff", 2));
    // ReportedMaxFrames caps what DLSSG.MultiFrameCountMax advertises (1 = 2x,
    // 5 = 6x). Still a testing build, so the ceiling is the full 5: pick the
    // multiplier in the FrameGen tab.
    mfg::g_settings.reportedMaxFrames.store(
        api->GetInt(plugin, "ReportedMaxFrames", 5));

    api->RegisterTab(plugin, "HLSFG", "HUD-less FG: LSFG shaders below the GUI, UI recomposed from the hudless delta", Draw,
                     nullptr);

    if (OPTI_API_HAS(api, Log))
        api->Log(plugin, OptiLog_Info, "HLSFG provider: ready");

    MFG_LOG_INFO("OptiPluginInit (plugin api v%u), multiplier=%d", api->version,
                 mfg::g_settings.multiplier.load());
    return true;
}
