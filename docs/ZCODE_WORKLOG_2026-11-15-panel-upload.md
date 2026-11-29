# ZCode worklog — 2026-11-15 panel upload round

Task: docs/ZCODE_TASK_2026-11-15-panel-upload.md. Offline only: no camera, no card, no
firmware, no publish, no release-archive touch. Private ARM VM stayed with the Pi task;
this round used native WSL user-mode binaries and qemu-arm TCG **user-mode** only (no
qemu-system VM session was started).

## Round-start identity (recorded before any change)

- `mod/metol/nxui_ximage.h` 659382b7f2440d69ba4c9eefbe2808244d4c792fd945ab756603f37a965c8e6f
  (the unverified rotation experiment: x-outer column-continuous transpose + per-column
  bbox merge + rotate/put/flush phase timing + nx_cpu_flush)
- `mod/metol/nxui.c` f400d2dd7777a3fb26c1f1d84024282b8910df9c98ead6bb39f87dae497fc76b
  (three XFlush→nx_cpu_flush + PANEL_DRAW rotate/put/flush/sync fields)
- `mod/metol/nxui_lut_panel.h` 742aa779944b28c207efcd9ca8a4b20adeab441623a23273d127eba4935b9d6b
  (unchanged at round start; still had raw XFlush inside draw_lut_panel)
- Before backups verified untouched all round:
  `before-nxui_ximage.h` 7c6cfe09…, `before-nxui.c` cfecaff3…, `before-nxui.arm` 12c08289…
  in outputs/review/2026-11-15-panel-upload/.
- Round-start build: `tools/build_metol.py --menu-only` had already succeeded per the task
  handoff; the round-start binary was an unverified experiment, not a release.

No AGENTS.md exists anywhere in this repository (checked all levels).

## Step 1 — pixel/bbox correctness of the actual functions (standalone C harness)

`scratch/zcode-panel-upload-2026-11-15/harness/` (sources copied to
outputs/review/2026-11-15-panel-upload/harness/). Design:

- Two translation units compile byte-verified copies of the production headers
  (`nxui_ximage_before.h` = the protected before backup, `nxui_ximage_after.h` = the
  workspace file; sha256 checked by `build.sh` against known states). Both expose the same
  driver API prefixed `nxui_b_`/`nxui_a_`. Real vendored nuklear (nuklear_impl.o), real
  Xlib/Freetype headers from the cross toolchain, and a faithful client-side Xlib emulation
  (xstub.c): XCreateImage with bitmap-pad rounding and configurable extra scanline padding,
  XDestroyImage through the XImage function-pointer union exactly as Xutil.h's macro calls
  it, XPutImage copying the requested subrectangle into a Drawable-sized screen buffer so
  the driver checks what the window would actually show.
- Production paths exercised: nk_xlib_init → nk_xsurf_resize → seed → nx_cpu_upload
  (partial/full/force_full) → nk_xsurf_blit (expose), plus the full nk_xlib_render widget
  path (see clear-skip below). The driver computes expected values independently (exact
  changed-pixel bounding box in rotated coordinates, full transpose model, screen mapping
  screen[Y][X] = logical(X, H-1-Y)) and never uses a re-implemented approximation of the
  production code.
- 15 correctness cases: cold full 480×800, no-op partial, single pixels (corners/center/
  tile edges), sparse every-17th, dense half box, unaligned boxes (3,5,101,203 and
  sparse 7,13,407,793), 16-pixel tile-edge rows/columns, XImage scanline padding +64 B,
  odd size 201×199, 16×16, retained-image outside damage, force_full, expose/blit,
  cold first partial (image_valid=0), size guard 801, plus a render-path clear-skip case
  (below). After every case both implementations' rotated buffers, emulated screens and
  counters are compared byte-for-byte.
- Two harness bugs were found and fixed during bring-up (damage boxes passed in rotated
  instead of logical coordinates — which the production code faithfully walked out of
  bounds, caught by ASan; and screen snapshots taken from the logical framebuffer instead
  of the emulated screen). The production code itself needed no change for these cases.

Result: **15/15 pass, byte-identical behavior between the experiment and the before
implementation, on all three: WSL x86-64 native, ASan build (heap-overflow clean), and
ARMv7 cross-built binary under qemu-arm TCG user-mode.** The experiment's per-column
bbox merge is pixel-exact vs the per-pixel merge.

## Step 2 — traversal-order screen (native + ARM userland), revert decision

Same-process interleaved A/B (identical patterns, identical damage boxes, alternating
reps, 60×5 native / 15×3 TCG), timing every call:

| workload (480×800, rotated upload incl. stub XPutImage) | native x86-64 after/before | ARM TCG after/before |
|---|---|---|
| full-rotate (unconditional transpose, no diff) | **0.83×** | **0.91×** |
| dense-diff (full-frame damage, all changed) | 1.04× | 0.98× |
| sparse-diff (every 17th pixel changed) | 1.22× | 1.12× |
| dial-row (slider-row damage ~142×44, text+knob change; the real per-tick shape) | **1.48×** | 1.02× |

Reading: the column-continuous order wins only where there is no diff scan (first frame /
expose full rewrite), and loses or ties on every diff-shaped workload; on the tuning
hot path it is 48 % slower on the host CPU, and TCG (instruction-count dominated) shows
no win to offset it. Per the task's fallback rule the transpose experiment was
**reverted to the before loop** in `mod/metol/nxui_ximage.h` (byte-identical loop body),
while the round's useful phase timing (`last_rotate_us/last_put_us/last_flush_us`,
`nx_cpu_flush`) was kept.

Two verification runs are kept apart deliberately:

- Revert-state run (`final-state-*.log`, header = before loop + timing, before the
  clear-skip): 16/16 pass; ratios 0.96–1.01 native / 1.00–1.01 TCG.
- **Final-state run (`clear-skip-final-*.log`, header = before loop + timing +
  clear-skip): native full 0.940 / dense 0.900 / sparse 1.007 / dial 1.050 /
  render-tuning-frame 0.902; ARM TCG full 1.089 / dense 1.038 / sparse 1.085 /
  dial 1.087 / render-tuning-frame 0.964.** The upload workloads drive a byte-identical
  `nx_cpu_upload` loop and never call `nk_xlib_render`, so the clear-skip cannot be their
  cause; the after arm does run with `nx_cpu_timing=1` (per-call clock_gettime ×2 for the
  rotate/put split) which the before arm does not, and TCG session variance spans the
  same order (the revert-state run measured the same byte-identical loop at 0.96–1.01).
  No conclusion is forced from these deltas either way — the same-VM comparison is the
  arbiter.

## Step 3 — probe parses the new stage fields (missing ≠ 0)

`tools/probe_panel_latency_vm.py`: PANEL_DRAW parsing now takes the extended tail
`rotate_us/put_us/flush_us/sync_us/clear_px` as an optional group. Old binaries' lines
parse without the tail and the extended medians are reported as `null` with
`extended_phase_draws=0` / `extended_phase_coverage` — never folded in as zeros. New
checks: `rotate_put_vs_upload_worst_excess_us` and `phases_attribution_consistent`
(rotate+put must fit inside the enclosing upload_us within 1 ms of clock jitter).
Self-tested on new-format, old-format and mixed logs plus an intentionally inconsistent
line (self-test script recorded in the worklog session; `PROBE_PARSER_SELFTEST_PASS`).

Also fixed en route: `draw_lut_panel()` still called raw `XFlush` on both of its draw
paths (nxui_lut_panel.h:484/574), so the flush phase was never measured on the LUT panel —
both now go through `nx_cpu_flush(display)`.

## Step 4 — one evidence-backed optimization: skip the redundant damage-box clear

Evidence for the biggest remaining cost: last round's same-VM medians put raster ~20 ms
and upload ~27 ms per tuning frame; the harness this round shows the upload loop itself
is already optimal (revert above), so the raster side was examined. nuklear emits a
full-body opaque `RECT_FILLED` window background every frame (nuklear.h:20466,
`fixed_background` default color item), so in `nk_xlib_render` the per-frame damage-box
clear (~89 k px on a real tuning tick: union of the 308×180 reference-image rect and the
slider row) only writes pixels the background immediately overwrites — the single largest
removable chunk of the raster phase.

Change (`mod/metol/nxui_ximage.h`, nk_xlib_render): before the clear, walk the command
list once mirroring the rasterizer's scissor evolution exactly; if one opaque
(a==255), unrounded RECT_FILLED covers the whole damage box, skip the clear and record
`last_clear_px` (0 when the clear runs). Painter-order independence argument: a covering
opaque rect erases anything before it and defines the blend base for anything after it,
so stale pixels can never leak. No worker, no animation, no switch.

Verification (added as harness case `render-clear-skip`, real nuklear widget frames
through nk_xlib_render on both header copies):

- covered scenes: `last_clear_px == last_raster_px` (skip active, exact damage area);
  background-hidden scene (nk_style_item_hide): `last_clear_px == 0` and the clear still
  erases stale content;
- repaint confinement: fill-colour-only steps change nothing outside the fill bounds;
- **byte equality with the always-clear before header at every step** (the skip path is
  indistinguishable from the reference), and garbage-independence across passes with
  different stale framebuffer content;
- ASan: **no heap-buffer-overflow reported**, but LeakSanitizer residue remains
  (harness-only lifecycle allocations: per-pass re-init of the nuklear context and the
  documented size-guard no-teardown) — not ASan-clean in the strict sense.

Measured saving of the whole per-frame render path on the tuning-tick shape (damage ≈
428×284 union box, `render-tuning-frame` workload): native x86-64 **0.90×** (27.6 →
24.9 µs p50), ARM TCG **0.96×**. These are cache-warm harness-loop numbers on x86/TCG;
no extrapolation to the device is made from them. No regression in either environment;
17/17 correctness checks pass in both.

## Step 5 — build and identity

- Final `tools/build_metol.py --menu-only` succeeded: `outputs/metol/nxui.arm`
  850138ce796fb26a0dbe1c9bf00cff8615f990a5de188fea4d9ffd146b99db8e.
- Concurrent writer observed: while this round was finishing, `outputs/metol/lut_engine.arm`
  (46c4ad7c…, self-recorded in `outputs/metol/lut-build-report.json`) was rebuilt at
  ~14:23–14:25 local — per the parent thread this was its **backend-only targeted
  rebuild**, not a Pi full build; my `--menu-only` never compiles engines. The candidate
  `nxui.arm` was re-verified byte-identical (850138ce…) after that build.
- Final sources: `nxui_ximage.h` e47051b5e155c810c8c64a8f09c497cfc8c71444780bb2786599279d587ca99b
  (= before loop + timing fields + clear-skip), `nxui.c` a53ff369… (flush timing + PANEL_DRAW
  fields incl. clear_px), `nxui_lut_panel.h` 88bdb159… (nx_cpu_flush on both paths).
- Full diffs vs the before baselines are exactly the intended deltas (checked line by line).

## VM coordination

The task doc released the full VM at 05:50:55 UTC (ECNU preview-cpu and DeepSeek both
confirmed user-mode only). Before starting: no qemu-system/qemu-arm process was alive
(WSL ps + Windows tasklist; the Oct 23 socket/handle.json were stale artifacts of a dead
pid). Three sessions were then run serially, one VM boot per session, each stopped
cleanly (afterwards: 0 qemu processes, 0 initramfs copies left):

### Same-VM baseline 12c08289 vs candidate (VM-time binary 850138ce)

Session reports carry per-variant painted frames, inter-paint P50/P95, longest gap,
last-input→final-paint, CPU after first frame, wakeups, consumed inputs, mid-burst
batches, final tune value, stage medians (event/reference/damage/raster/upload plus
rotate/put/flush/sync/clear_px) and the clear-skip activation. Summary (baseline →
candidate):

| workload | painted | P50 / P95 ms | last-in→final | CPU ms | raster µs (median) | clear-skip |
|---|---|---|---|---|---|---|
| burst (813) | 28→27 | 41/49 → 40/54 | 35→43 | 478→453 | — (no changed px) | 3 skip frames (rate 0.111) |
| sweep (93) | 35→34 | 152/279 → 161/185 | 7→10 | 1489→1291 | 19989→17206.5 (−14%) | 34/34 (rate 1.0), 11.7M px skipped |
| pingpong (103) | 25→26 | 94/147 → 102/206 | 14→16 | 1115→1443 | 18506→17297.5 (−7%) | 26/26 (rate 1.0), 8.4M px skipped |

All probe gates passed in all three sessions (input consumption, final value, final
latency, changing-pixel coverage / mid-burst paints) and the final frames are
**byte-identical** — verified inside the guest with `cmp` (0 differing bytes;
"IDENTICAL" recorded in each session's `final_pixel_diff_in_vm`).

- burst r1 pixel flake: r1 reported differing final-frame hashes (before 57252a3a… vs
  candidate 6c42e005…) while every behavioral check passed. r2 reproduced the baseline
  hash exactly (57252a3a…); r3 with an in-VM `cmp` proved 0 differing bytes. The r1
  mechanism is unidentified; recorded as a fixture-level flake, superseded by r3's
  byte-identical proof, raw evidence preserved untouched. Full PPM transfer over the
  serial channel times out (~1.15 MB), so the probe now localises pixel differences
  in-guest (`perf/pixel-diff.sh`).
- Judgement: the clear-skip is **kept**. Its target stage (raster) improved in both
  changing-pixel workloads with 100 % activation on painted changing frames; mixed
  counters (pingpong CPU 1115→1443 ms, P95 147→206 ms, +1 painted frame; sweep CPU
  1489→1291 ms, P95 279→185 ms) move in both directions across workloads and carry a
  known confound — the candidate emits per-frame clock_gettime calls inside the timed
  stages under NX_PANEL_TRACE while the baseline binary predates those fields. No
  regression is attributed to the clear-skip itself; no device extrapolation is made.
  With NX_PANEL_TRACE off (device default) the timing branches compile to a flag check.

## Follow-up corrections (parent review, same round)

1. `all_actionable_passed` was set false at follow-up open (the VM part was still
   outstanding) and set true again only after the three sessions above passed.
2. The unfounded "Cortex-A9 in-order / conservative lower bound on device benefit"
   reasoning was withdrawn — the A9 is an out-of-order core and no device extrapolation
   is made from cache-warm harness numbers.
3. Final-state harness ratios are now quoted from the actual `clear-skip-final-*.log`
   runs (native full 0.940 / dense 0.900 / sparse 1.007 / dial 1.050 /
   render-tuning-frame 0.902; ARM TCG full 1.089 / dense 1.038 / sparse 1.085 /
   dial 1.087 / render-tuning-frame 0.964) — the earlier 0.96–1.01 numbers are kept
   only as the revert-state reference run, clearly labelled; no noise-vs-benefit
   conclusion is forced, the VM comparison above is the arbiter.
4. ASan wording: no heap-buffer-overflow reported, but LeakSanitizer residue remains
   (harness lifecycle) — not ASan-clean in the strict sense.
5. Engine attribution corrected: `lut_engine.arm` 46c4ad7c… was the **parent thread's
   backend-only targeted rebuild**, not a Pi full build.
6. The production comment in `nxui_ximage.h` no longer cites the discarded experiment:
   it now only explains why the current row-major scan keeps the damage box exact
   (`final-comment-only.diff` is the archived comment-only delta). Rebuilt candidate:
   `outputs/metol/nxui.arm` **16ce39439e00a92215fd21d9e7a86bb24e98cb16590d077c4b23b57d6599728d**
   from source c555de5d…; the VM ran the pre-correction binary 850138ce… (identical
   compiled code, hash recorded in every session report).

## Execution boundaries

No camera/card/firmware access; nothing published; release archive untouched; protected
production paths (runtime/*, remote/custom_key, installer tools) untouched; Pi's capture
runtime files untouched. Only my owned files changed: `mod/metol/nxui_ximage.h`,
`mod/metol/nxui.c`, `mod/metol/nxui_lut_panel.h`, `tools/probe_panel_latency_vm.py`, plus
new harness/evidence directories.


## Final follow-up round (parent performance rejection, same session)

Parent rejected "all passed": pingpong CPU 1115→1443 ms (+29 %) and P95 147→206 ms (+40 %)
are measured regressions, and an instrumentation confound needs a matched control before
any keep/revert decision. State flipped to not-passed first, then a bounded close-out:

1. **Matched-control A/B (identical instrumentation, only clear-skip vs always-clear).**
   Scratch tree `scratch/zcode-panel-upload-2026-11-15/ab/metol/` = full mod/metol copy
   whose `nxui_ximage.h` replaces only the clear-skip block with an unconditional clear
   (same `last_clear_px` writes, same timing calls, no pre-scan; no production switch).
   Same compile flags. Built `nxui-always-clear.arm` a4c4a3fe… vs the production
   clear-skip candidate 16ce3943…. Two pairs only, AB/BA order balanced:
   - **sweep (AB, baseline first)**: painted 34 vs 36, P50 175 vs 208 ms (+19 %), P95 258
     vs 324 (+26 %), per-paint CPU 48.8 vs 63.4 ms (**+30 %**), total CPU 1659.7 vs 2282.4
     (**+37 %**), raster 21616.5 vs 23602.5 µs (+9 %), identical uploaded pixel volume,
     inputs 93/93 both, final frames byte-identical (in-VM cmp IDENTICAL).
   - **pingpong (BA, baseline second)**: painted 30 vs 27, P50 106 vs 121 ms (−12 %), P95
     218 vs 192 ms (+13 %), per-paint CPU 59.2 vs 58.3 ms (≈equal), raster 19935 vs 23760
     µs (−16 %), upload −7 %, total CPU higher for clearskip with 3 more paints, final
     frames byte-identical.
   **Decision: the clear-skip is REVERTED.** No pair shows a clear overall win and the
   sweep pair is an outright regression. TCG session variance is large (the same
   byte-identical upload loop measured 0.96–1.01 in one round and 1.04–1.09 in another),
   so magnitudes are uncertain in both directions; the burden was on the optimization to
   show a clear win and it did not. Mixed results are reported as mixed; no claim that
   all optimizations are effective.

2. **burst-r1 hash investigation.** The 16-character hash was a display truncation in my
   delivery text: the stored `pixels-candidate.sha256` is complete (92 bytes, full
   64-hex 6c42e005d7367eb83a729a8b4710adf8b2169144b1374a35f88d85a595e8e37b), so serial
   truncation is ruled out and the r1 mismatch is real. r1's candidate trace is
   structurally identical to r3's (27 paints, same final-frame shape, EXIT identical)
   and r3's candidate has the same skip pattern (3 frames, 796176 px) with byte-identical
   frames — the mechanism stays unidentified (r1 PPMs were destroyed with the VM); it is
   recorded as real-and-unreproduced, not a fixture flake, and r3 does not overwrite the
   r1 verdict. Probe boundary hardened: a collected sha256 line must match
   `^[0-9a-f]{64}  /perf/final-<label>.ppm` or collection fails loudly.

3. **result.json corrections.** `vm_comparison.results.variants.binary_sha256` renamed to
   `pixels_sha256` (they are final-snapshot hashes; the real ELF identities live in each
   session report's `binaries`); `remaining`/`scope_note`/`vm_coordination` updated to the
   actual post-VM state; `all_actionable_passed` reflects the full outcome with the
   performance verdict stated as "no gain kept" — functional gates are not used to
   endorse performance.

4. **ELF loaded-section check.** Direct byte reproduction of 850138ce/16ce3943 is
   impossible (documented ccXXXXXX temp-name nondeterminism), so both historical sources
   were rebuilt minutes apart and compared: full-file difference = 6 bytes, all inside the
   non-loaded symbol string table; **every ALLOC section byte-identical** (.text 158828 B,
   .rodata 129452 B, .data 524 B, .got 564 B; section headers identical). Evidence:
   `outputs/review/2026-11-15-panel-upload/elf-section-check.log`.

5. **Revert applied to production.** `nxui_ximage.h` 264059bc… = before transpose loop +
   rotate/put/flush timing + `nx_cpu_flush` (no pre-scan, no `last_clear_px`); `nxui.c`
   is byte-identical to the round-start state f400d2dd… (the revert removed exactly this
   round's clear_px addition); `nxui_lut_panel.h` keeps the `nx_cpu_flush` fix
   (88bdb159…). Rebuilt: `outputs/metol/nxui.arm` **8414f301630fdf9821c6bd0ca7b99958ba5dd5370bf4dfa06654c53d1bd095ce**.
   The probe now also accepts PANEL_DRAW lines with stages but without clear_px (its own
   optional group), self-tested on old/post-revert/clear-skip-era formats
   (`probe_parser_selftest.log`). The matched-control baseline sessions double as VM
   evidence for the always-clear behaviour the revert restores; no extra VM run was spent
   within the two-pair budget.

VM hygiene after all seven sessions: 0 qemu processes, 0 initramfs copies. Boundaries
held: no card, no device, no flash, no publish, engines/remote untouched, no other
agents' files touched.
