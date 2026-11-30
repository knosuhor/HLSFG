# Automated multi frame (x3) check on the NVIDIA Streamline sample, so testing
# needs no game launch, loading or cutscene skipping.
#
# What it does:
#   1. sets [DLSSG] InterpolationCount=2 (x3) in the sample's OptiScaler.ini,
#      restoring the previous value on exit;
#   2. arms the provider's frame dump (mfg-dump.txt) into a scratch folder;
#   3. starts StreamlineSample.exe -d3d12 for a fixed number of seconds (the
#      donut scene animates by itself, so camera motion is always there);
#   4. stops it, removes the dump config, then runs
#      dump_analyze <dir> phases  -> checks every generated slot against
#      slot/(count+1) and prints a verdict;
#   5. prints the provider log lines that matter for pacing (groups/short and
#      frame time) from the same run.
#
# usage:
#   powershell -ExecutionPolicy Bypass -File tools\run-x3-phases.ps1
#   powershell ... -InterpolationCount 3 -Seconds 30      # x4
#   powershell ... -HostDir "D:\...\game\bin\x64"         # a game instead
#
# ORDER MATTERS for a game: the multiplier and the frame cap are read by
# OptiScaler at startup, so run this script FIRST and start the game after it
# armed; the script then waits for the captures while the game is played. With
# the game already running the dump still arms (the provider polls
# mfg-dump.txt whenever no budget is live), but the run is whatever
# multiplier the host already had - the analysis prints the measured one.
# Two things keep boot phases from eating the run: the provider REFUNDS pairs
# that carry no motion (logos, loading, menus) and the script re-arms a fresh
# budget when the captures stall. -ManualArm goes further: it arms only when
# you press Enter in gameplay.
# Keep the game focused during the captures: alt-tabbing away freezes the
# camera (static pairs) and a throttled host can gap the evaluates.

param(
    [string]$HostDir = "C:\Users\knosu\Streamline_Sample\_bin",
    [int]$InterpolationCount = 2,          # 1 = x2, 2 = x3, 3 = x4, up to 6
    [int]$FpsCap = 60,                     # Reflex cap, 0 = uncapped
    [int]$Height = 1440,                   # the sample is trivial at 1080p
    [int]$MaxFrames = 600,                 # sample only: 0 = run for -Seconds
    [int]$Seconds = 25,                    # sample only, when MaxFrames = 0
    [int]$TimeoutMinutes = 15,             # game host: how long it may take
    [switch]$KillGame,                     # game host: close it when done
    [string]$DumpDir = "C:\Users\knosu\mfgtest\dumps-x3",
    [int]$Frames = 400,                    # captures to collect (2 per group at x3)
    [double]$MinMotion = 0.75,             # a pair below this carries no motion
    [int]$Every = 1,                       # capture 1 group in N: spreads the
                                           # same budget over minutes, which is
                                           # what a LATE artefact needs
    [switch]$ManualArm                     # game host: arm when you press Enter
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
$analyzer = Join-Path $repo "build-tools\Release\dump_analyze.exe"
$exe = Join-Path $HostDir "StreamlineSample.exe"
# The sample and a game are different hosts: requiring StreamlineSample.exe
# unconditionally made the script exit before arming anything in game mode
# (measured 2026-11-29: "no StreamlineSample.exe" and no captures).
$isSample = Test-Path $exe
# OptiScaler reads its ini at startup, so the multiplier and the frame cap only
# apply to a host that starts AFTER this patch. The dump config is different:
# the provider retries reading mfg-dump.txt on every generate dispatch while it
# is unarmed, so arming mid-session works (measured in the code: DumpSetup is
# only called while g_dump.pitch == 0).
$runningHost = @(Get-Process -ErrorAction SilentlyContinue |
    Where-Object { $_.ProcessName -match 'Cyberpunk2077|Control|StreamlineSample' })
$patchIni = $runningHost.Count -eq 0
if (-not $patchIni) {
    Write-Host ("WARNING: {0} is already running." -f ($runningHost[0].ProcessName)) -ForegroundColor Yellow
    Write-Host "  - the frame dump still arms (it is read live), so captures WILL be collected;" -ForegroundColor Yellow
    Write-Host "  - but the multiplier and frame cap from this script do NOT apply to a" -ForegroundColor Yellow
    Write-Host "    running host: OptiScaler reads its ini at startup. This run is therefore" -ForegroundColor Yellow
    Write-Host "    whatever x-factor the host already has - the analysis below reports it." -ForegroundColor Yellow
    Write-Host "  - to measure a chosen multiplier: close the host, run this script, start" -ForegroundColor Yellow
    Write-Host "    the host after it armed (the script waits for the captures)." -ForegroundColor Yellow
}
$ini = Join-Path $HostDir "OptiScaler.ini"
# the sample uses the provider folder name "MFG", the games use "HLSFG"
$provider = Get-ChildItem -Path (Join-Path $HostDir "custom") -Directory -ErrorAction SilentlyContinue |
    ForEach-Object { Join-Path $_.FullName "dlssg" } |
    Where-Object { Test-Path (Join-Path $_ "nvngx_dlssg.dll") } |
    Select-Object -First 1

if (-not (Test-Path $analyzer)) {
    Write-Host "dump_analyze.exe missing - build it:"
    Write-Host "  cmake -S `"$repo`" -B `"$repo\build-tools`" -DMFG_BUILD_TOOLS=ON"
    Write-Host "  cmake --build `"$repo\build-tools`" --config Release --target dump_analyze"
    exit 1
}
if (-not $provider) { Write-Host "no custom/<name>/dlssg provider folder under $HostDir"; exit 1 }

$dll = Join-Path $provider "nvngx_dlssg.dll"
$builtDll = Join-Path $repo "build\Release\nvngx_dlssg.dll"
$haveHash = (Get-FileHash $dll -Algorithm SHA256).Hash
$wantHash = if (Test-Path $builtDll) { (Get-FileHash $builtDll -Algorithm SHA256).Hash } else { "" }
Write-Host ("provider: {0}" -f $dll)
if ($wantHash -and $haveHash -ne $wantHash) {
    Write-Host "WARNING: the host holds a different build than build\Release (build with MFG_DEPLOY_GAMES=ON)" -ForegroundColor Yellow
}

# --- x3 via OptiScaler's ini -------------------------------------------------
$iniOriginal = Get-Content $ini -Raw
$patched = $iniOriginal
if ($patched -match '(?m)^\[DLSSG\]') {
    if ($patched -match '(?m)^InterpolationCount=') {
        $patched = [regex]::Replace($patched, '(?m)^InterpolationCount=.*$', "InterpolationCount=$InterpolationCount")
    } else {
        $patched = [regex]::Replace($patched, '(?m)^\[DLSSG\]\r?\n', "[DLSSG]`r`nInterpolationCount=$InterpolationCount`r`n")
    }
} else {
    $patched += "`r`n[DLSSG]`r`nInterpolationCount=$InterpolationCount`r`n"
}

# The frame cap must come from OptiScaler: the sample's own -Reflex_fpsCap is
# overridden, because OptiScaler sets the Reflex options itself for FG. Its
# [Framerate] FramerateLimit drives the same Reflex limiter (guide 6.3/13).
if ($FpsCap -gt 0) {
    if ($patched -match '(?m)^\[Framerate\]') {
        if ($patched -match '(?m)^FramerateLimit=') {
            $patched = [regex]::Replace($patched, '(?m)^FramerateLimit=.*$', "FramerateLimit=$FpsCap")
        } else {
            $patched = [regex]::Replace($patched, '(?m)^\[Framerate\]\r?\n', "[Framerate]`r`nFramerateLimit=$FpsCap`r`n")
        }
    } else {
        $patched += "`r`n[Framerate]`r`nFramerateLimit=$FpsCap`r`n"
    }
}
if ($patchIni) { Set-Content -Path $ini -Value $patched -NoNewline }
else { Write-Host "  (ini left untouched: the host is running)" }

# --- arm the dump ------------------------------------------------------------
# The provider re-reads mfg-dump.txt whenever its mtime changes: rewriting the
# file re-arms a fresh budget mid-session (a boot phase that ate the budget no
# longer needs a game restart) and deleting it disarms. Static pairs - boot
# logos, loading screens, menus, a frozen tag - are REFUNDED by the provider,
# so $Frames counts only captures that actually carry motion.
function Arm-Dump([int]$budget) {
    Set-Content -Path (Join-Path $provider "mfg-dump.txt") `
        -Value @($budget, $DumpDir, ("motion={0}" -f $MinMotion),
            ("every={0}" -f $Every)) -Encoding ASCII
}
Remove-Item $DumpDir -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Path $DumpDir | Out-Null
Remove-Item (Join-Path $provider "hlsfg.log") -Force -ErrorAction SilentlyContinue
if ($ManualArm -and -not $isSample) {
    Write-Host "The dump is NOT armed yet." -ForegroundColor Yellow
    Write-Host "  Start the game, get into gameplay and moving, then press Enter here" 
    Write-Host "  and switch back to the game: the budget starts with your gameplay,"
    Write-Host "  so no capture can be spent on boot videos or loading screens."
    [void](Read-Host "press Enter when you are in gameplay")
}
Arm-Dump $Frames

$isSample = Test-Path $exe   # already resolved above; kept for the branch below

if ($isSample) {
    Write-Host "running the sample at x$($InterpolationCount + 1) ..." -ForegroundColor Green
    # A light sample at an uncapped frame rate says nothing about multi frame:
    # the pair displacement collapses and every phase looks "correct". The
    # sample exposes the guide's own remedy - the Reflex limiter - plus a fixed
    # frame count so a run is deterministic.
    $sampleArgs = @("-d3d12", "-logToFile", "-height", "$Height")
    if ($FpsCap -gt 0) { $sampleArgs += @("-Reflex_mode", "1") }
    if ($MaxFrames -gt 0) { $sampleArgs += @("-maxFrames", "$MaxFrames") }
    Write-Host ("  args: " + ($sampleArgs -join " "))
    Write-Host ("  expect ~{0} real fps ({1} presented, {2} ms per group)" -f
        $(if ($FpsCap -gt 0) { [math]::Round($FpsCap / ($InterpolationCount + 1)) } else { 0 }),
        $FpsCap, $(if ($FpsCap -gt 0) { [math]::Round(($InterpolationCount + 1) * 1000 / $FpsCap) } else { 0 }))
} else {
    Write-Host ("game host ready at x{0} - START THE GAME YOURSELF now." -f
        ($InterpolationCount + 1)) -ForegroundColor Green
    Write-Host "  the dump is already armed, so loading screens are fine:"
    Write-Host "  load a save, check the multiplier in the FrameGen tab, then walk"
    Write-Host "  or strafe for ~10 s. This window waits for the captures."
    Write-Host ("  target {0} captures, up to {1} min; the game is left running." -f
        $Frames, $TimeoutMinutes)
}

try {
    if ($isSample) {
        $p = Start-Process -FilePath $exe -ArgumentList $sampleArgs `
            -WorkingDirectory $HostDir -PassThru
        if ($MaxFrames -gt 0) {
            $p.WaitForExit(($Seconds + 120) * 1000) | Out-Null
        } else {
            Start-Sleep -Seconds $Seconds
        }
        if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
    } else {
        # The game is started by the user: launching it from here proved
        # unreliable (Steam/launcher wrappers), and a wrong exe guess silently
        # did nothing. Arming plus waiting is all this script should do.
        Write-Host ("  keep the game FOCUSED while it counts: alt-tabbing away stops" )
        Write-Host ("  camera motion (static pairs prove nothing) and a throttled or" )
        Write-Host ("  minimised host can gap the evaluates, which re-primes the graph." )
        $deadline = (Get-Date).AddMinutes($TimeoutMinutes)
        $lastPrinted = -1
        $lastHave = 0
        $stallSince = Get-Date
        while ((Get-Date) -lt $deadline) {
            Start-Sleep -Seconds 5
            $have = @(Get-ChildItem $DumpDir -Filter "interp_*.raw" `
                -ErrorAction SilentlyContinue).Count
            if ($have -ne $lastPrinted) {
                Write-Host ("  captures: {0}/{1}" -f $have, $Frames)
                $lastPrinted = $have
            }
            if ($have -ge $Frames) { break }
            if ($have -ne $lastHave) {
                $lastHave = $have
                $stallSince = Get-Date
            } elseif ($have -gt 0 -and
                ((Get-Date) - $stallSince).TotalSeconds -ge 20) {
                # Nothing usable for 20 s: the budget was spent by a boot or
                # loading phase that did move (an animated logo), the host is
                # paused, or FG is off. Rewriting the config re-arms; the
                # provider only polls while unarmed, so this takes a budget.
                Write-Host ("  no progress for 20 s - re-arming {0} more captures" -f
                    ($Frames - $have)) -ForegroundColor Yellow
                Arm-Dump ($Frames - $have)
                $stallSince = Get-Date
            }
        }
        if ($lastPrinted -le 0) {
            Write-Host "`nNO captures at all. Two causes, both cheap to check:" -ForegroundColor Yellow
            Write-Host "  - the provider only arms the dump once per host process: a budget" -ForegroundColor Yellow
            Write-Host "    already spent in this session needs a game restart;" -ForegroundColor Yellow
            Write-Host "  - frame generation must be ON in the game (Evaluate must run)." -ForegroundColor Yellow
        }
        [console]::beep(880, 200)
        Write-Host "`ncaptures done - you can alt-tab back." -ForegroundColor Green
        if ($KillGame) {
            Get-Process | Where-Object {
                $_.ProcessName -match 'Cyberpunk2077|Control' } |
                ForEach-Object { Stop-Process -Id $_.Id -Force }
        }
    }
} finally {
    if ($patchIni) { Set-Content -Path $ini -Value $iniOriginal -NoNewline }
    Remove-Item (Join-Path $provider "mfg-dump.txt") -Force -ErrorAction SilentlyContinue
}
Start-Sleep -Seconds 2

# --- results -----------------------------------------------------------------
$index = Join-Path $DumpDir "index.txt"
if (-not (Test-Path $index)) {
    Write-Host "no captures: the provider never armed (check $provider\hlsfg.log)" -ForegroundColor Yellow
    exit 1
}
& $analyzer $DumpDir phases
# Second, independent question: is the tagged hudless the same instant as the
# backbuffer? A tag that trails by one frame judders by construction, and it
# lags in every frame, so this needs no judder window - the phase analysis
# above and this one answer different questions.
Write-Host ""
& $analyzer $DumpDir tag
# Third: consecutive groups must share a frame (srcold of group N == srcnew of
# group N-1, byte for byte). A break means the ring or the host's frame
# sequence was not consecutive, which invalidates the phase numbers above.
Write-Host ""
& $analyzer $DumpDir ring

# The multiplier the host ACTUALLY ran is the only ground truth, and index.txt
# records it per capture. When the ini could not be patched (host already
# running) this is the line that tells x2 from x3.
$measured = $null
$counts = @(Get-Content $index | ForEach-Object {
        $f = $_ -split '\s+'
        if ($f.Count -ge 4) { [int]$f[3] } })
if ($counts.Count -gt 0) { $measured = ($counts | Measure-Object -Maximum).Maximum }
if ($measured -ne $null) {
    Write-Host ("`nmultiplier measured: host asked for {0} generated frame(s) -> x{1}" -f
        $measured, ($measured + 1))
    if ($patchIni -and $measured -ne $InterpolationCount) {
        Write-Host ("  WARNING: expected {0} generated frame(s) from the ini patch - the" -f
            $InterpolationCount) -ForegroundColor Yellow
        Write-Host "  host did not apply it (check [DLSSG] InterpolationCount in $ini)." -ForegroundColor Yellow
    }
}

$log = Join-Path $provider "hlsfg.log"
if (Test-Path $log) {
    Write-Host "`nprovider log, pacing summary:"
    $dumpLines = Select-String -Path $log -Pattern "dump armed|dump complete|dump disarmed|dump skipped a static pair"
    if ($dumpLines) {
        Write-Host "`ndump budget:"
        $dumpLines | Select-Object -Last 5 | ForEach-Object { Write-Host ("  " + $_.Line) }
    }
    Select-String -Path $log -Pattern "per-slot multi frame|host skipped slots|frame time avg" |
        Select-Object -Last 6 | ForEach-Object { Write-Host ("  " + $_.Line) }

    # Did the cap actually hold? The logged group interval IS the host frame
    # time, and a group is (N+1) presented slots, so the expectation is
    # (N+1)/cap seconds. An average far below it means the host ignored the
    # limit and the run proved nothing about multi frame pacing.
    if ($FpsCap -gt 0) {
        $n = if ($measured -ne $null) { $measured } else { $InterpolationCount }
        $target = ($n + 1) * 1000.0 / $FpsCap
        $m = Select-String -Path $log -Pattern "frame time avg=(\d+)ms max=(\d+)ms" |
            Select-Object -Last 1
        if ($m) {
            $avg = [int]$m.Matches[0].Groups[1].Value
            $max = [int]$m.Matches[0].Groups[2].Value
            if ($avg -lt $target * 0.6) {
                $v = "CAP NOT IN EFFECT - the run is too fast to prove anything"
            } elseif ($max -gt $avg * 2) {
                $v = "cap held, but frame times are jittery (max >> avg)"
            } else {
                $v = "cap held, frame times stable"
            }
            Write-Host ("`ncap check: avg={0}ms max={1}ms target={2}ms -> {3}" -f
                $avg, $max, [math]::Round($target), $v)
        }
    }
}
