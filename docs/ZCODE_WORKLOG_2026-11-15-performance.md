# ZCode worklog — 2026-11-15 performance round

Task: docs/ZCODE_TASK_2026-11-15-performance.md. Offline only: no camera, no card, no
flashing, no publish. Panel binaries are compared inside one private ARM VM per workload.

## Round-start identity (recorded before any change)

Sources (sha256, all untouched by other writers at check time — no active VM, no qemu
processes, no live writes on these files):

- `mod/metol/nxui.c` cfecaff30fe9cac63ab6b565ba315fbbb2aa688eb1fe99f99a2b9fb7e723e4fd
- `mod/metol/nxui_lut_panel.h` 742aa779944b28c207efcd9ca8a4b20adeab441623a23273d127eba4935b9d6b
- `mod/metol/nxui_ximage.h` 7c6cfe099487c27ad97e6cc273e564da77fb19519fdc10beeb6747813e1222a4 (restored post-experiment state, matches PI round record)
- `mod/metol/lut_table_cache.h` b1e8b8aeaa003bdfaaeffd77a74271cd90baae2e6fbcfe04c5782717ac709d7e
- `mod/metol/lut_tune_cache.h` 6f3f1984a5fe0e7e5a7bf02e9918d780314ee8d15fe22228ec127d40ded47660
- `mod/metol/remote/custom_key.h` ef3102b6982915c69c137e0d51426f5ad74a16bcb25a173d27d99e61cbe5b6a2
- protected production paths `runtime/smartfilter_ram.c`, `runtime/smartfilter_session.inc`,
  `runtime/ipcs_session.c`, `runtime/smartfilter_ipcs.c`, `runtime/lut_ram_blob.c`:
  hashed at round start (7d7038b3…, e9731cb3…, 7916c340…, 14ed80c2…, 5a83deba…); none
  modified this round.

Binaries at round start (11:28–11:29 local, built by the preceding round after its last
source edits at 11:17/11:27):

- `outputs/metol/nxui.arm` fd6ccf9c56ba10fba5702c71efb2820fdcaebba9a2c5d09b8481eca2a58cf29f
- `outputs/metol/remote/nx-remote-controller.arm` c692333daa429eda9c82f0ed991066365df3cdff73dc79bb5f7a0494f6a8c666
- published control binary: `nx300m-mod/bin/nxui.arm` inside
  `outputs/releases/v0.1.0-preview.8/NX300M-MOD-SD-v0.1.0-preview.8.zip` =
  d9023a60dd6ba82ad560494af37cb2943187429f350593da268e0bc8b057db31 (extracted read-only to
  `scratch/zcode-perf-2026-11-15/published/`; the release archive itself was not modified).

### Start-binary note (wording corrected after main-thread review)

A round-opening verification rebuild (`tools/build_metol.py --menu-only`) overwrote
`outputs/metol/nxui.arm`; the fd6ccf9c bytes are **not preserved anywhere**, so no byte- or
section-level comparison against them is possible. What was actually verified: two
consecutive rebuilds from the identical 11:17 sources differ in exactly **6 bytes**, and
those bytes sit in a non-executed part of the image (the GCC temporary object name
`ccsWCW22.o` vs `cczXHkOt.o` inside the symbol string table, pulled in via the
LTO-compiled libgcc division helpers). That proves the build's nondeterminism surface, not
the equivalence of the lost fd6ccf9c to the new artifact. The equivalence is an assumption
based on the source-identity chain (sources last modified 11:17/11:27, fd6 built 11:28,
rebuilds from those same sources), recorded as such rather than as a byte-level proof:

- `outputs/metol/nxui.arm` (this round's rebuild) 12c08289cb73529148ca2724db443c3d1a6d1a50bdbdf993754ad5ed76b82285

All A/B numbers in this round compare the published d9023a60 binary against this rebuild;
behavioral conclusions do not depend on the 6 identity bytes.

## Measurement plan

`tools/probe_panel_latency_vm.py` gained a third workload `pingpong`: 20 groups of 5
same-direction wheel keys injected every ~10 ms, alternating direction per group
(net zero, value stays within −5…5, never saturates), then the same 3-key tail and one
KP_Down as the other workloads. Arrival stays below the 64-event drain cap but above one
key per 40 ms slot, so fresh input is pending at every frame boundary — the workload the
previous rounds explicitly listed as missing ("现有 sweep 的输入节拍约 150 ms，不能拿它宣称
连续积压时的最高帧率").

Three VM sessions, each comparing published vs round-start in the same guest:

1. `panel-burst-r1` — saturated 813-press burst (cheap-frame cadence, input completeness).
2. `panel-sweep-r1` — existing 30×3 triangle wave (changing-pixel frames at 80 ms pacing).
3. `panel-pingpong-r1` — continuous unsaturated input (changing-pixel frames under backlog).

## Measurement results (all checks passed, final pixels identical per workload)

`panel-burst-r1` (saturated 813-press burst, cheap frames, value pinned at the limit):

| metric | published d9023a60 | round-start rebuild |
|---|---|---|
| painted frames | 26 | 27 |
| inter-paint P50 / P95 | 41 / 52 ms | 40 / 50 ms |
| last input → final paint | 47 ms | 36 ms |
| CPU after first frame | 478 ms | 536 ms |
| wakeups | 28 | 28 |
| wheel presses consumed | 813 | 813 |

`panel-sweep-r1` (30×3 triangle wave, every painted frame changes pixels):

| metric | published | round-start rebuild |
|---|---|---|
| painted / with upload | 33 / 33 | 33 / 33 |
| uploaded pixels | 6 826 999 | 6 826 999 (identical) |
| inter-paint P50 / P95 | 172 / 241 ms | 165 / 194 ms |
| hold-gated skips (wakeups) | 31 (65) | 0 (34) |
| last input → final paint | 7 ms | 5 ms |

The followup round's scheduling claims reproduce against the published binary: the wasted
hold-gated skip after every paint is gone (wakeups 65 → 34) while painted frames and pixels
stay identical, and the burst-end latency drops 47 → 36 ms.

`panel-pingpong-r1` (NEW: 20×5 keys at ~10 ms pacing, alternating direction; input pending
at every frame boundary, value stays within −5…5, never saturates) — this is the measurement
the previous rounds explicitly listed as missing:

| metric | published | round-start rebuild |
|---|---|---|
| painted / with upload | 22 / 21 | 27 / 27 |
| uploaded pixels | 4 295 899 | 5 270 899 |
| inter-paint P50 | 109 ms | 92 ms |
| inter-paint P95 | 197 ms | 136 ms |
| CPU after first frame | 990 ms | 1152 ms |
| wheel presses consumed | 103 | 103 |
| final tune | [3,0,0,0,0,0,0] field 1 | identical |

Interpretation (wording corrected after main-thread review): this is one new same-VM
measurement group of the **previous** round's already-committed scheduling changes; this
round itself made zero production changes. Under this specific input workload the
round-start binary refreshes changing frames at P50 ≈ 92 ms (P95 136) versus ≈ 109/197 for
the published one, while CPU rises 990 → 1152 ms because 5 more changing frames are painted.
The claim is limited to "refresh interval under this input workload": the measured arrival
evidence (every active-window frame boundary consumed ≥1 event on the round-start binary,
28/28; 23/27 on published, never two consecutive input-less frames; median 10 events/frame
against the 64-event drain cap) shows input stayed continuously available, but the queue
never saturated, so this is not a queue-backlog maximum-rate measurement and no broader
max-FPS chase was done. The phase attribution comes from the measured medians of the same
trace (event drain 2 ms median, reference rebuild 5 ms, damage scan ~0.2 ms, raster
~20 ms, rotated upload ~27 ms, whole draw 56 ms median) — the largest measured phases are
rasterization and upload, not an arithmetic-sum proof about scheduling. Software VM numbers
only; device FPS is a separate measurement.

## Step-2 audit: repeated work in LUT switching / tuning

All four listed redundancy classes are already handled in the production paths:

- same-state reference recomputation: `lut_update_reference()` caches by look index and
  `memcmp` of the tune (`lut_reference_cached_tune`), and the unmixed buffer is rebuilt only
  when table/tune/scene changed (`lut_reference_unmixed_dirty`);
- no-op draws when only out-of-range keys arrive: `lut_adjust` refuses saturated values
  without dirtying, and the command-damage backend skips uploads for unchanged frames
  (`PANEL_UPLOAD skipped=23` in the burst session);
- per-paint state-file reads: none in any production-reachable draw path. The only
  per-paint `fopen` sites (preview-backend ×2, shutter-limit, dial-lock) are reachable only
  through the legacy recipe panel (`gui_ini.NX300M` checkbox/preview rows), and the
  production launchers only start `--lut` (lut-panel.sh) and `--mfw-services`
  (panel.sh, fn-panel.sh); `gui_mfw.NX300M` carries no `preview-toggle` row;
- repeated LUT loads: LOOK-CACHE serves the reference tables (4 reads/session).

One change was implemented, built and then **reverted**: a 400 ms due-cache for the three
/var/run markers with invalidation at action start/finish and page load. It builds clean
(preserved at `scratch/zcode-perf-2026-11-15/candidate-marker-cache.arm`, 405f22b2…), but the
reachability audit above showed every cached read sits on a path no production launcher
reaches, so it has no measurable effect and was removed; `mod/metol/nxui.c` is back to the
exact round-start bytes (cfecaff3…). Recorded as the step-2 answer: no further effective
offline change was found in this class without re-attempting the reverted multi-region
renderer experiments.

## Boot-entry wait (step 3)

- BOOT-KEY reason-split retry (window-unavailable → 100 ms, context/X → 1000 ms) is present
  in the current remote sources and binary. Two measurement sessions this round:
  - `boot-key-current-r1` (partial, **defective pass**): the guest script aborted with exit 1
    after four samples — offsets 1500/1900 never ran, `remote-5.log`/`remote-6.log` do not
    exist — yet `passed=true` because the probe only required ≥1 sample per variant. Root
    causes (from the raw serial/trace logs, evidence preserved unmodified): (a) the guest
    waits used `n=$((n+1)); [ "$n" -lt N ]; usleep` under `set -e`, so the *first wait to
    reach its cap* (sample 5's fixture-alive wait, >6 s under TCG) failed the `[` command and
    killed the whole script instead of just ending that wait; (b) `main()` recorded
    `probe_exit_code=1` without failing; (c) an off-by-one meant `remote-0.log` (sample 0's
    own log) was never collected at all.
  - `boot-key-current-r2` (strict rerun, `--shell-trace`, full 6 offsets): `probe_boot_key_vm.py`
    fixed — all guest wait guards are `if`-guarded (a capped wait now records evidence and
    continues), `main()` fails on guest exit ≠ 0, on any missing/duplicated/invalid
    (window_ms/ready_ms/w2r) sample, on any missing per-sample guest log, and collects
    every `remote-N.log`/`stock-N.log` at the guest's 0-based indices plus
    `boot-key-leftovers.txt`. Result: guest exit 0, 6/6 expected samples, no
    missing/duplicate/invalid, window→ready = 660/690/430/420/520/450 ms, worst 690,
    median 520 (probe's upper-median convention). Session-to-session fixture variance is
    large (r1's four samples measured 220–380 ms), so the verified claim is the policy
    structure and a ≤~0.7 s in-fixture tail, with the precise device number left to hardware.
- Panel first frame stays as PI's BOOT-2 measured: ~289 ms process→ready in the fixture,
  dominated by the one cold full-frame path (first glyph rasterization + full raster +
  rotated 1.5 MB upload + XSync fence); no repeated cold read or serial wait was found to
  remove, and the LOOK-CACHE already serves startup file work. The minimal device entry
  point stays the FIRST_FRAME env-stamp line on the serial console.

## Gate re-runs (candidate = round-start rebuild 12c08289)

The stored gates recorded the preceding round's build (d9023a60); the followup nxui
scheduling changes postdate them, so per the task's reuse rule they could not stand in for
the current binary. Re-run with assertions untouched:

| gate | result | note |
|---|---|---|
| wait-vm (`probe_panel_idle_vm.py`) | passed | hidden-apply wait 26 wakeups / zero_delay=0 (baseline 4118); all menu navigation checks pass |
| selection-vm (`probe_lut_selection_vm.py`) | passed | LUT selection/tune/favourites contracts on the current binary |
| arm-vm menu entry (`probe_lut_menu_entry_vm.py`) | passed | click→list median 202 ms vs 1017 ms baseline (0.20×) |
| playback Custom (`probe_playback_custom_vm.py`) | passed (r2) | remote rebuilt from current sources inside the run; OK/Fn/MENU + focus restoration + album short/long-press pass |

`playback-custom-r1` failed before any playback key ran: the synthetic camera fixture never
reached playback mode inside its 15 s window (trace.log is the wait loop timing out,
actions.txt empty, the remote itself had reached NX_CUSTOM_KEY_READY). A fresh retry (r2)
passed completely, so r1 is recorded as a fixture-timing flake with raw logs preserved.

## Round outcome

- Production sources: unchanged from round start (the marker-cache experiment was reverted;
  `nxui.c` verified back at cfecaff3…). The candidate delivered for the next packaging
  decision is the measured round-start rebuild `outputs/metol/nxui.arm` 12c08289 plus the
  untouched remote c692333d.
- Measured: the new pingpong instrument provides one same-VM measurement group showing the
  previous round's scheduling changes refresh changing frames at P50 ~92 ms / P95 ~136 ms
  under this input workload (published: ~109/197 ms; CPU 990 → 1152 ms with 5 more changing
  paints). See the corrected interpretation above for the claim limits.
- No further offline-effective change was found in the task's redundancy classes; the one
  implemented candidate was reverted for being production-dormant, and the reverted
  renderer experiments were not re-attempted.
- Evidence: `outputs/review/2026-11-15-zcode-performance/` (session dirs + result.json);
  worklog: this file. VM hygiene: all sessions stopped, zero initramfs copies left, zero
  qemu processes.

## Follow-up round (main-thread review fixes, same session)

Scope: finish the accepted-with-gaps items only; no panel test re-runs, no production
changes.

1. **boot-key probe defect fixed and strictly re-run.** r1's `passed=true` with
   `probe_exit_code=1` and 4/6 samples was a probe bug (lenient pass rule + `set -e` guard
   abort), described under "Boot-entry wait" above. `tools/probe_boot_key_vm.py` now fails
   unless the guest exits 0 and every expected variant×offset sample appears exactly once
   and fully observed (window/ready/w2r > 0, no missing per-sample logs). The strict
   `--shell-trace` rerun (`boot-key-current-r2`) covers all six offsets with guest exit 0.
   r1 evidence is preserved untouched.
2. **Wording corrections.** The pingpong numbers are one new measurement group of the
   previous round's scheduling changes (zero production change this round; CPU 990 →
   1152 ms with 5 more changing paints reported alongside); the claim is limited to the
   refresh interval of this input workload, backed by the measured per-frame arrival data
   (28/28 active-window frames consumed ≥1 event, median 10 events/frame vs the 64-event
   cap — never a saturated queue), not "true max frame rate". The paint-cost attribution
   quotes the measured phase medians (event drain 2 ms, reference rebuild 5 ms, damage
   ~0.2 ms, raster ~20 ms, upload ~27 ms, draw 56 ms median) instead of an arithmetic-sum
   inference.
3. **Start-binary note corrected.** fd6ccf9c was not preserved; only the 6-byte
   non-executed-section difference between two same-source rebuilds was verified. The
   equivalence of the lost binary to the new artifact is an assumption from the source
   identity chain, recorded as such.
4. **Final identity re-verification** of sources, current binaries, protected production
   files, Windows installer tools and Release attachments: see `result.json`
   `final_identity_check`.


## Parent closeout

Parent verified six exact boot offsets and guest exit 0, current production and protected-source identities, candidate identities, Windows tool identities and all six unchanged release attachments. Parent tightened the test tool further: bounded waits terminate on timeout, coverage checks exact labels/offsets, timestamp differences agree, missing leftover logs fail, and failed verdict exits nonzero. POSIX shell syntax, five timeout failure paths and five actual-AST verdict failure cases passed; no further full VM rerun was needed for these failure guards (r2 reached no wait cap). Probe remains test-only. Agent-reported 16:05/16:10 timestamps were ahead of the actual parent clock; corrected audit metadata is in result.json, with original reported values retained. Device steps no longer assume a 400ms hardware limit.
