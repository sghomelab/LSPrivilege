[English](pass13-prewalk-canary-plan.md) | [简体中文](pass13-prewalk-canary-plan_ZH.md)

# Pass 13 pre-walk neighborhood canary plan (2026-12-29)

Change level: **L** (attack-critical path: the select_stack deposit → walk-invite
boundary gains a new fail-closed gate; shipped execution config changes value).
Plan written per `docs/development/documentation-standards.md` before any code.

## Current state and baseline

- Branch `codex/pass13-prewalk-canary` @ `f8a5b927`, tree clean at planning time.
  Baseline binary for `cmp_disasm`: `build/native/ghostlock.baseline-pass13`
  (NDK r30-beta2 build of this exact commit, saved before any edit).
- Evidence base (operator trace artifacts):
  - **Winner run**: sprayed page `ffffff887eb90000` lands ~32 GiB above
    `img_end=ffffff8038000000` (high-VA spray-cluster family), zerocheck ok
    slot=`ffffff887eb92000`, `lock_target mode=slot`, walk fired, **W1 ACHIEVED**.
  - **night-2 attempt 1**: page `ffffff8066748000` = `img_end` + ~0.74 GiB;
    route failed. **night-2 attempt 2**: page `ffffff803e258000` = `img_end` +
    ~99 MB (image-adjacent class); zerocheck ok slot=`ffffff803e25a000`, GUARD
    pass, DIAGNOSIS20/21 verdict=ok, then the trace dies mid-`sched_setattr`
    walk (panic class). Nothing classified the landing REGION before the invite;
    every page-side gate only inspected words INSIDE the owned window.
  - **night-1**: four consecutive `zerocheck=fail` rejects (offsets 11977–12169
    decimal = 0x2ED9–0x2F89 chunk-relative; under the select delta -0xe80 these
    map into the slot region 0x2000–0x3000), mismatched words carrying small
    even values `0x2040/0x2080/0x20c0/0x2100` where the plant expects
    zeros/pointers (recycled-slab size-field residue class). The attempt aborted
    (`step=37`) but the abort carried no classification token.
- Existing gates and their limits:
  - PREGATE (DIAGNOSIS18): dormant (`kPageReaderAvailable=false`), logs
    UNVERIFIED/proceed — no kernel-read primitive exists.
  - DIAGNOSIS20/21 + WALKGATE: advisory stamps; `kWalkGateAdvisory=true`
    (pass12b) means they never veto. They inspect words INSIDE
    `[heap.current.base, +kPayloadChunkSize)` only.
  - zerocheck/plant checks: EXACT equality over the local plant image
    (`heap.skb_buffer`, the readable half); fail closed on mismatch, but name
    nothing beyond PLANT_RECYCLED and are region-blind.
  - Trigger guard (consumer side): fail-closed at fire time; unchanged.
- Known leak found by audit: `pselect_put_waiter_word()` only WARNs when a word
  cannot be placed into an fd_set — the deposit stays incomplete and the walk is
  still invited. Every other setup/zerocheck failure path aborts before arming
  (table below).
- No kernel-content read primitive exists in this tree; `kTaskSideReaderAvailable`
  stays `false`. All canary inputs must be known arithmetic plus the local plant
  image (userspace-readable half).

## Goals and constraints

Goals:

1. **Pre-walk canary**: after deposit verification (`class=sprayed` admissions)
   and `lock_target` resolution, BEFORE the sched_setattr walk is invited
   (`consumer_go` arm / `preselect_enter`), classify the landing site as
   `wrong_region | slot_recycled | foreign_neighbor`. On any bad class log
   exactly `[*] CANARY verdict=bad reason=<token> landed=<va> img_end=<va>`
   and abort the attempt fail-closed (backend backoff → next attempt). NEVER
   invite the walk on a canary failure.
2. **Name the zerocheck evidence**: the final zerocheck-exhaustion abort emits
   the same CANARY bad line with `reason=slot_recycled`; each intermediate
   rejected candidate additionally emits an auxiliary `CANARY detail` line whose
   got-word matches the night-1 recycled signature. The existing bounded-retry →
   abort behavior is kept unchanged.
3. **Close the placement leak**: an unplaceable fd_set word aborts the deposit
   (fail closed) instead of warning-and-inviting.
4. **`w1_attempts` 15 → 25** everywhere the shipped config pins 15: with the
   canary, failed attempts are cheap and non-fatal; the retry ladder absorbs
   false rejects.

Constraints / non-goals:

- No new kernel-read primitive; `kTaskSideReaderAvailable` stays `false`; no
  change to `read_task_word`'s declaration-only seam.
- DO NOT TOUCH: `MM_PARTIALS=5`, settle timings (`w1/w2/w3_settle_us`), CPU
  affinity logic, PR#960 handshake paths, PiRace trigger logic
  (threads.cpp consumer critical section / arm semantics), profile geometry
  data, payload word layout (the canary plants NO new stamps; it only reads
  the existing plant image), gradle/CI files, `kernelsnitch/`, the v1 converter,
  GLK1 format, `kWalkGateAdvisory=true`.
- Scope: the select_stack route only. TCP/multicast consumers keep their current
  behavior (their setup-failure paths already skip `execute()` via
  `run_route_lifecycle`).
- The canary is a NEW route-level veto mechanism, distinct from the advisory
  WALKGATE; the advisory contract (stamp, never veto) is untouched.
- Audit invariant: EVERY line matching `CANARY verdict=bad` coincides with an
  aborted attempt (no verdict=bad line is ever stamped on a proceeding path).

## Canary decision table (class → trigger → action)

Check order is spec-pinned, first failure wins:
`wrong_region` → `slot_recycled` → `foreign_neighbor`.

| class | trigger | data source | action |
|---|---|---|---|
| `wrong_region` | `landed == 0`, or `landed < img_base`, or `landed < img_end + kCanaryMinImageGap` (8 GiB), or `landed >= g_direct_map_end` (upper bound applied only when it is > `img_end`) | `heap.current.base` vs `profile::detected_image_span()` and `kernel::g_direct_map_end` — pure arithmetic, no reads | CANARY bad line; `select_stack_build_fdsets` returns -1 → callers `fail(37)` → `execute()` never arms → backend backs off → next attempt |
| `slot_recycled` | armed-slot window (0x40 bytes = 8 words, BOTH chunk copies) != rebuilt expectation `{0, node_va, 0, 0, canary×4}`; OR any zerocheck reject's got-word matches the recycled signature `[0x2000, 0x2200]` even (naming at the reject/abort sites only) | local plant image (`skb_buffer`) — readable half only; armed-slot geometry from `attack::slot_geometry` (single authority); expectation rebuilt with `memory::rt_mutex_canary` + `build_rt_mutex_header` field contract | same abort; at zerocheck rejects an auxiliary detail line names the signature word, the mandated bad line fires once at the exhaustion abort |
| `foreign_neighbor` | any sampled neighborhood word != expected canary, or the plant buffer is absent/unrepresentable (fail closed) | edge bands of BOTH chunk copies of the send buffer: chunk-local `[0x000,0x100)` and `[0x7F00,0x8000)` (128 words total), all outside the stamp-exclusion windows — pure-canary territory immediately around the owned window inside our known mapping | same abort |
| *(ok)* | all three checks pass | — | additive observability line `[*] CANARY verdict=ok landed=<va> img_end=<va>`; deposit completes (`deposit_done`); the walk MAY be invited |

Stamp grammar (allocation-free snprintf, mirrors `full_chain_stamp_line`):

```
CANARY verdict=bad reason=<wrong_region|slot_recycled|foreign_neighbor> landed=%016llx img_end=%016llx
CANARY verdict=ok  landed=%016llx img_end=%016llx
```

Both go through `pr_info` so the durable line carries the mandated `[*]` prefix.
An auxiliary `[-] CANARY detail ...` line (pr_warning) may accompany a bad
verdict or a zerocheck reject with the offending offset and want/got words for
device forensics; it is additive and never replaces the mandated line.

Threshold rationale (numbers checkable against the traces):

- Observed-good landings: `ffffff884ac70000`, `ffffff885e2e8000`,
  `ffffff887eb90000`, `ffffff88d8268000`, `ffffff88e0ce0000`,
  `ffffff88e1b18000` — all ≥ img_end + ~32.3 GiB.
- Observed-bad/suspect: `ffffff803e258000` (img_end + ~99 MB, panicked
  mid-walk), `ffffff8066748000` (img_end + ~0.74 GiB, route failed).
- `kCanaryMinImageGap = 0x2_0000_0000` (8 GiB) sits >10× above the worst
  suspect and >4× below the best good: no known-good page is rejected, every
  known-bad page is. The upper bound reuses `kernel::g_direct_map_end`
  (built-in `DIRECT_MAP_END=0xffffff9000000000`, refined by the heap-prep iomem
  measurement — night-1 measured `ffffff8900000000`, which accepts every
  observed-good page).
- Recycled-signature range `[0x2000, 0x2200]`, even only: night-1's owner words
  `0x2040/0x2080/0x20c0/0x2100` ⊂ range. Real pointers/zeros/canaries in the
  window are either 0, ≥ `0xffffff80...`, or `0xCA66...`, so no legitimate word
  can collide; odd values and values outside the range are excluded to avoid
  false positives.
- Epistemology (same as DIAGNOSIS20/21): with no kernel-read primitive,
  "readable" means containment/equality over the LOCAL plant image at gate time
  — the bookkeeping/stamp contract. The kernel-side neighborhood beyond the
  owned window cannot be verified; that residual blind spot is documented, not
  papered over (no new primitive is invented to close it). Class 1 is pure
  host-side arithmetic over VA landmarks and needs no readback at all.

## Fail-closed path audit (zerocheck / route-setup → walk invite)

| # | path | behavior today | invite reachable? | pass13 action |
|---|---|---|---|---|
| 1 | `prepare()`: missing page base/lock/fops → `fail(30)` | lifecycle skips `execute()` | no | none needed |
| 2 | `prepare()`: pipe / F_DUPFD failure → `fail(31/32)` | skip | no | none needed |
| 3 | `prepare()`: `build_fdsets != 0` → `fail(37)` (zerocheck exhausted, PLANT_RECYCLED, header_node_assert, deposit-word reject, **new: canary bad**) | skip | no | canary hook lives inside `build_fdsets`, so every one of these aborts before any arm |
| 4 | `execute()`: lock-slot budget exhausted → `fail(36)` + break | before arm | no | none needed |
| 5 | `execute()`: retry page prepare failure → `fail(35)` + break | before arm | no | none needed |
| 6 | `execute()`: retry `build_fdsets != 0` → `fail(37)` + break | before arm | no | canary re-runs on the rebuilt page |
| 7 | `pselect_put_waiter_word()` cannot place a word → warn only | **deposit incomplete, arm proceeds** | **YES (leak)** | fixed: placement failure aborts `build_fdsets` (return -1 → `fail(37)`) |
| 8 | consumer TRIGGER-GUARD abort → `consumer_go=0`, seq ends | no fire | no (fire level) | unchanged |
| 9 | WALKGATE advisory verdict (`kWalkGateAdvisory=true`) | stamps only | n/a | unchanged (pass12b contract) |
| 10 | zerocheck intermediate rejects (≤4 per build) | rotate fresh slot; final failure aborts via row 3 | no | each reject now ALSO emits the auxiliary CANARY detail naming line when its got-word matches the recycled signature; the exhaustion abort emits the mandated bad line |
| 11 | PLANT_RECYCLED / header_node_assert aborts (post-zerocheck re-read) | `fail(37)`, own tags | no | unchanged tags; no CANARY line (their established vocabulary already names the class; audit invariant keeps verdict=bad ⇔ abort) |

Invariant after pass13: **no sched_setattr walk is ever invited for a select_stack
attempt unless the canary stamped `verdict=ok` for that attempt's deposit.**

## Data-flow / control-flow differences

Before: `prepare()/execute()` → `select_stack_build_fdsets` (zerocheck → plant
re-read → header assert → deposit words) → return 0 → `execute()` arms
`consumer_go` → `preselect_enter` → consumer walks. Region-blind; placement
failure warn-only.

After (added gate shaded):

```mermaid
flowchart TD
  A[deposit_begin] --> B[zerocheck pick_lock_slot]
  B -- "reject x<=4" --> B1["detail line names recycled signature\nrotate fresh slot"]
  B1 --> B
  B -- "pick fails x4" --> X1["CANARY verdict=bad reason=slot_recycled\nreturn -1 -> fail 37 -> no invite"]
  B -- pick ok --> C[plant re-read + header/node assert]
  C -- mismatch --> X2[PLANT_RECYCLED abort\nreturn -1 -> no invite]
  C -- ok --> D[lock_target resolve + deposit words]
  D -- "word unplaceable" --> X3[NEW: abort deposit\nreturn -1 -> fail 37 -> no invite]
  D -- ok --> E{NEW prewalk canary\n1 wrong_region 2 slot_recycled 3 foreign_neighbor}
  E -- bad --> X4["[*] CANARY verdict=bad reason=... landed=... img_end=...\nreturn -1 -> fail 37 -> no invite\nbackend backoff -> next attempt (w1_attempts=25)"]
  E -- ok --> F["[*] CANARY verdict=ok landed=... img_end=...\ndeposit_done stage -> return 0"]
  F --> G[execute: arm consumer_go -> preselect_enter]
  G --> H[consumer sched_setattr walk\n(DIAGNOSIS20/21 + WALKGATE advisory unchanged)]
```

Invariants:

- The `deposit_done` stage banner now implies canary pass for that attempt; a
  canary abort leaves no `deposit_done` tag (the CANARY line is the durable record).
- No new owned object, pointer or resource: the canary borrows
  `g_exploit_session.heap` fields and the profile/kernel spans strictly inside
  the existing route scope (all users stop accessing before the existing
  disarm/destroy endpoints; PI/waiter lifetimes untouched).
- Guard mode (`lockslot_ok=false`, legacy stamp): wrong_region + foreign_neighbor
  still run; the armed-slot window check is skipped (no armed slot). Mode
  semantics (reported-not-fatal) unchanged apart from the canary itself being
  able to abort.
- `plant_delta` computation is hoisted out of the `lockslot_ok` block (same
  formula, single source) so guard/spray mode canaries use the identical active
  delta; zerocheck behavior is bit-identical.

## Compatibility and rollback

- Wire/GLK1: no format change. `w1_attempts` is an existing PLAIN field; only
  its shipped VALUE moves 15 → 25. Kotlin merge order is unchanged (controller
  still merges `execution-tuning.conf` presets; per-profile overrides win, so
  the six assets pinning 15 are bumped in the same batch).
- Native/Kotlin stay version-bound per branch policy; no migration, no compat
  shim, no version number added (per AGENTS.md).
- Test fixtures that hardcode `w1_attempts` values (ProfileRoundTripTest `3L`,
  backend_dataflow_test `3`, profile_binary_test/HoconSupportTest synthetic
  `15`) test the CODEC/PARSER, not shipped asset values — deliberately
  unchanged.
- Rollback: the branch is additive; reverting the pass13 commits restores the
  previous behavior exactly. A device run on an older binary is unaffected.
- Risk register:
  - False reject stalls an attempt → absorbed by the 8 GiB margin (>4× below the
    best known-good), `w1_attempts=25`, and the existing backoff ladder
    (`route failed; backing off` → usleep → next attempt). Trials 70/71/72's
    stall lesson is respected: the canary only fires on classes with hard
    device evidence, never on an unknown word.
  - `KERNEL-PANIC-01` (known env/timing flake): same-build PASS/panic/PASS is
    possible; causality requires same-build reproduction + cold rerun per
    AGENTS.md — applies to the (deferred) device gate, not to this batch.

## Change list

| file | change | reason |
|---|---|---|
| `src/core/race/walk_replay.hpp` | new "pass13 (PREWALK-CANARY)" section: `kCanaryMinImageGap`, recycled-word bounds, `CanaryReason` tokens, `CanaryIn`/`CanaryVerdict`, `canary_word_recycled()`, `prewalk_canary()` (three checks, first-failure-wins, allocation/syscall-free), `canary_stamp_line()` + `canary_detail_line()` formatters; adds `<cstddef>` + `attack/write_guard.hpp` includes | verdict engine lives with the other walk-gate layers; header-only so host tests link without kernel headers |
| `src/core/route/select_stack_route.cpp` | (a) canary hook at the end of `select_stack_build_fdsets` (after deposit words, before `deposit_done`); (b) recycled-signature detail naming inside the zerocheck reject callback + mandated bad line at the exhaustion abort; (c) `pselect_put_waiter_word` placement failure becomes fatal (returns int32_t, callers abort); (d) `plant_delta` hoisted to function scope | wiring + leak closure; glue supplies session/profile/kernel values to the pure engine |
| `src/core/tests/prewalk_canary_test.cpp` | new host test: every bad class + boundary vectors + pass case + stamp/detail grammar + check ordering + real-plant integration (links `payload_builder.cpp`, mirroring `plant_canary_test`) | L-level verification requirement |
| `src/Makefile` | add `prewalk_canary_test` rule + `NATIVE_HOST_TESTS` entry | build system touch required by the new test (not gradle/CI) |
| `app/src/main/assets/kernel_profiles/execution-tuning.conf` | `w1_attempts = 15` → `25` | shared default governs devices without a per-profile pin |
| `app/src/main/assets/kernel_profiles/5.15.41-….conf`, `5.15.119-….conf`, `5.15.167-….conf`, `6.1.138-…g51f8c580613d….conf`, `6.1.145-…g9b69cc399ae1….conf` | `w1_attempts = 15` → `25` | per-profile pins would otherwise override the shared default back to 15 |
| `docs/kernel_profiles/defaults.md` + `defaults_ZH.md` | `stages.w1_attempts` row `15` → `25` + rationale note | bilingual doc sync (shipped behavior changed) |
| this plan (+ `_ZH`) | design record with decision table, audit, diagram, verification matrix | L-level requirement |

## Verification matrix

| batch | command | expected result |
|---|---|---|
| 1 docs | review; bilingual pair present | plan EN+ZH committed together |
| 2 canary core | `make -C src native-host-tests` | all green incl. new `prewalk_canary_test` |
| 2+3 build | `ANDROID_NDK_HOME=/home/node/ondk make -C src ghostlock` | no NEW warnings (baseline already carries 2 pre-existing `-Wsign-conversion` in `tcp_zerocopy_route.cpp`) |
| 2+3 lint | `make -C src lint-tidy` | no NEW findings (baseline carries 3 pre-existing: kernelsnitch ArrayBound + backend nullability ×2, toolchain drift) |
| 3 attack-path | `python3 tools/cmp_disasm.py build/native/ghostlock.baseline-pass13 build/native/ghostlock` | IDENTICAL (strict) or reviewed annotation-only diffs on the 8 attack functions |
| 4 config | `grep -rn "w1_attempts" app/src/main/assets` | no remaining `= 15`; everything 25 |
| device gate | cold boot, fixed CPU pair, single route, KernelSU unloaded; log under `Download/ghostlock-debug-log/<time>/` | deferred — no device in this environment (deviation, reported) |

Environment deviations (recorded, not silently skipped):

- This container ships neither `make` nor a system C/C++ compiler. Provisioned:
  portable GNU make 4.4.1 (Alpine apk musl binary via its loader) + Zig 0.15.2
  under `~/tools`; host tests run via `HOST_CXX="<zig> c++ -target
  x86_64-linux-musl"` wrappers. The zig driver enables UBSan by default and its
  musl sysroot lacks transitive `stdint.h`, so the local wrappers add
  `-fno-sanitize=all -include stdint.h` (upstream-parity shims; NO repo file
  changes for the environment). The Android build/lint-tidy/cmp_disasm use the
  real NDK r30-beta2 clang at `/home/node/ondk`.
- Pre-existing baseline state on clean `f8a5b927` in this environment: NDK build
  emits 2 `-Wsign-conversion` warnings (`tcp_zerocopy_route.cpp:354,381`);
  `lint-tidy` reports 3 findings (kernelsnitch/utils.h ArrayBound;
  cve_2026_43499_backend.cpp NullPassedToNonnull + FixedAddressDereference).
  Gate interpretation: pass13 must introduce ZERO new warnings/findings.
- No JDK → `./gradlew :app:testDebugUnitTest` cannot run here. Batch 4's
  Kotlin-side impact is asset VALUES only (no code change); Kotlin tests that
  read shipped values compare dynamically (ControllerOverrideTest baseline vs
  reset), and the hardcoded-15 fixtures are synthetic codec tests — consistency
  verified by grep + the native round-trip suite.
- No physical device → the device gate and its archival record remain open; the
  branch is delivered ready-for-device with host/NDK/lint/cmp_disasm evidence.

## Explicit preservation (out of scope)

- `kernelsnitch/` (upstream verbatim), `LegacyProfileConverter.kt` v1 path,
  `put32/put64`, `FIELD`/PLAIN/OPT macros, GLK1 v2 object-segment format.
- `MM_PARTIALS=5`, all `*_settle_us`, `recommended_cpus`/affinity code.
- threads.cpp consumer critical section, trigger guard, PR#960 handshake,
  arm/disarm semantics, `kWalkGateAdvisory=true`, `kTaskSideReaderAvailable=false`.
- Payload word layout, stamp offsets, canary magic (`rt_mutex_canary`), plant
  builders/checkers (the canary consumes them read-only; no additive stamp is
  introduced — the existing plant image already carries every expectation the
  canary needs).
- Route catalog, profile field tables, component model, `route_catalog_test` /
  `RouteCatalogAgreementTest` two-sided agreement (no new fields/routes).
- TCP/multicast routes and their consumers.
- `6.1.134-android14-11-maybe-dirty.conf` (already `w1_attempts = 25`).
- Synthetic test fixtures pinning codec values (15/3) — they do not read shipped
  assets.

## Progress

- [x] Batch 1: plan doc EN + ZH committed (`pass13:` prefix) — `b678f7c2`
- [x] Batch 2: canary verdict engine + stamp formatters in `walk_replay.hpp`;
      `prewalk_canary_test` + Makefile wiring; host tests green — `c66eb7be`
      (38 binaries, exit 0)
- [x] Batch 3: route wiring (hook, zerocheck naming, placement fail-closed,
      plant_delta hoist) + audit record; NDK build + lint-tidy + cmp_disasm
      — see verification record below
- [x] Batch 4: `w1_attempts` 15→25 (6 assets) + defaults docs EN/ZH sync —
      all seven shipped confs now read 25; Kotlin-side impact is asset values
      only (fixtures unchanged by design; see Compatibility section)
- [ ] Push `codex/pass13-prewalk-canary` to origin (no force); report SHAs + results
- [ ] Device gate + archival: DEFERRED (environment limitation, reported)

### Batch 3 verification record

- NDK build (`make -C src ghostlock`, NDK r30-beta2): exit 0, exactly the 2
  pre-existing `-Wsign-conversion` warnings (`tcp_zerocopy_route.cpp:354,381`);
  ZERO new warnings from pass13 code.
- `make -C src lint-tidy`: exactly the 3 pre-existing baseline findings
  (kernelsnitch/utils.h ArrayBound; cve_2026_43499_backend.cpp ×2). One NEW
  finding introduced by the engine (`bugprone-misplaced-widening-cast`,
  detail formatter) was fixed by moving the cast inside the addition;
  re-run is clean at baseline parity.
- `tools/cmp_disasm.py build/native/ghostlock.baseline-pass13
  build/native/ghostlock`: the 6 comparable attack functions report
  LAYOUT-SHIFT (identical instruction counts/shapes; no SHAPE-DIFF, no
  DIFF). The 2 MISSING multicast workers are absent from BOTH binaries
  (baseline-vs-baseline reproduces the same MISSING lines and RESULT: FAIL),
  so the FAIL verdict is a pre-existing build-configuration fact, not a
  pass13 regression.
- Manual review of all 112 differing instructions (required by AGENTS.md for
  non-strict results): EVERY diff is an `adrp` page-materialization whose
  mnemonic + register operands are byte-identical; the only operand variation
  is the page immediate, shifting by 0 or ±0x1000 — page-granular link-layout
  relocation from the added code/strings (the companion `add #imm12` words are
  untouched because a page shift preserves the low 12 bits). Zero control-flow,
  arithmetic or memory-operand changes; the attack/prep/reclaim ordering
  invariant holds (instruction sequences equal length and shape). Classified
  as reviewed annotation-level difference per the gate contract.

### Pass 13c addendum: batch-4 delta audit + golden re-freeze (2026-12-30)

**Task.** Batch 4 raised `w1_attempts` 15→25 in six shipped confs
(`execution-tuning.conf` plus five release overrides;
`6.1.134-android14-11-maybe-dirty.conf` was already pinned at 25).
`NativeDocumentEquivalenceTest` locks every builtin release's
`NativeProfileDocument.toBinary()` wire bytes against
`app/src/test/resources/native-doc-golden.sha256`, so the bump necessarily moves
those bytes. Per the delivery contract the drift had to be proven field-exact
before re-freezing; any unintended field stops the refresh.

**Audit method (field-exact).** Two captures of all resolvable builtin releases
through the real `AndroidProfileConfigController.nativeDocument()` path (same
controller construction as the equivalence test; captured via a throwaway
Robolectric harness, removed after the evidence was recorded): OLD with the six
confs reverted to `w1_attempts = 15`, NEW at the committed `= 25` state — 76
releases per round, zero unresolved. Every GLK v2 document was decoded per the
encoder layout in `profile-core/src/main/kotlin/com/ghostlock/app/data/NativeProfile.kt`
(16-byte header `magic/version/frontend/backend/route_kind/release_len/reserved`
→ release string → section count → per section `[name_len|name|i32 count]` →
per entry `[key_len|key|i64 raw bits]`) and compared field-by-field: header
fields, release string, section order and presence, the full field-presence set,
and every value.

**Result.** 76 releases compared:

- 75 releases differ in exactly one field — `execution.stages/w1_attempts`
  15→25. Header, release, section order, presence set and all other values are
  identical between rounds.
- 1 release (`6.1.134-android14-11-maybe-dirty`) shows zero differences: its own
  conf pins `w1_attempts = 25` independently of the shared tuning conf and it was
  outside the revert scope. Its distinct sibling release
  `6.1.25-android14-11-maybe-dirty` inherits the shared value and drifted
  single-field like the other 74.
- Violations (any other field, presence or structural change): **0**. The
  batch-4 delta moved nothing but `w1_attempts`; the refresh proceeded.

Per-release evidence (verdict per decoded wire comparison):

| Release | Verdict |
| --- | --- |
| 5.10.198-android12-9-00085-g226a9632f13d-ab11136126 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.10.236-android12-9-00014-gb97c62c4e7d1-ab13436420 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.15.119-android13-8-g6ff5097ee32a-ab1764665171 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.15.167-android13-8-00017-gb1f32b310a30-ab12826353 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.15.178-android13-8-00025-g7feb0b0b7cd8-ab14134651 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.15.189-android13-8-00004-g1c3825f8ac0a-ab14110541 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.15.189-android13-8-00016-g51bba4309aac-ab14546557 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.15.206-android13-8-00056-g3f87b8704e9e-ab15683575 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 5.15.41-android13-8-g8dc4c75ab7d8-ab1673212412 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.115-android14-11-ga2521ca27699-ab13294383 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.118-android14-11-ga3b9c44908dd-ab13320413 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.118-android14-11-gca0ef6d17716-ab13624819 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.134-android14-11-maybe-dirty | none — wire bytes identical (pinned 25 pre-batch-4) |
| 6.1.138-android14-11-g0c3d559bcd85-ab14529422 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.138-android14-11-g151cf2b6bfbe-ab13719792 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.138-android14-11-g2ecae636cf9b-ab14676408 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.138-android14-11-g44bda9e8f6e9-ab13792638 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.138-android14-11-g51f8c580613d-ab13911623 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.138-android14-11-g6ab8c9a86a33-ab14396278 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.138-android14-11-g965475777129-mi | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.145-android14-11-g09f1c0074ad7-ab14226177 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.145-android14-11-g11c274d0441f-ab14259673 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.145-android14-11-g74d1702dab4d-ab14669069 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.145-android14-11-g9b69cc399ae1-ab14819715 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.145-android14-11-geaa643a2c0ee-ab14763719 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.157-android14-11-g82d681c9b06b-ab14634535 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.157-android14-11-ga8b0b542991e-ab15601211 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.157-android14-11-gbd23337e42e7-ab14791245 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.162-android14-11-g5e8b0cffebd1-ab15202165 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.162-android14-11-g65896c4edca1-ab15242664 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.162-android14-11-g752d9c17787d-ab15574904 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.162-android14-11-gce140c0e5bf5-ab15450923 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.25-android14-11-maybe-dirty | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.1.78-android14-11-gb6577b760481-ab12075023 | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.23-android16-5-g16e473de48a3-abogki462654244-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.23-android16-5-g75e9b1c7ae7c-abogki463945075-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.23-android16-5-g82efd98459a2-ab14457512-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.23-android16-5-ga8f88ad96df3-ab13929693-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.23-android16-5-gb2a876903b49-ab14541642-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.23-android16-5-gf1bdb13583da-ab13761046-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.30-android16-5-g1750f757fabe-ab13938768-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.30-android16-5-g6e872b4863d6-ab13847919-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.38-android16-5-g1d46253471dd-ab15048002-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.38-android16-5-g3c4da6410bcb-ab13872285-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.38-android16-5-g665eafb62659-ab14778838-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.38-android16-5-g74ad46052215-ab14494108-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.38-android16-5-g844001fb8721-ab14552068-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.12.38-android16-5-gb575a0b6e647-ab14355190-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.102-android15-8-gab8eb70a71b8-ab14350911-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.102-android15-8-gb01b41c2647c-ab15574720-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.102-android15-8-gfe76d1bc97fd-ab14689815-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-g21be90ecfb5e-ab15480137-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-g2e6b9c3812c5-ab15114928-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-g608a629fedf7-ab15154340-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-g93e223c276e7-abogki500782043-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-gbf8cd367de7a-ab15314822-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-gc44b714366cc-abogki519650608-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-ge56cf6b09cca-ab15511674-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-ge58033dc8ea6-abogki498046332-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.118-android15-8-gebdfad32d749-ab15099304-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.127-android15-8-gb947b5758b2a-ab15580855-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.30-android15-8-g24ffe62b0a0e-abogki387229724-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.30-android15-8-g54dcbfbef792-ab12368803-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.30-android15-8-g6b55ce738535-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.77-android15-8-g4a507830d890-ab13636293-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.77-android15-8-g63ce7556864c-ab13994517-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.77-android15-8-gca30f3b4bef6-abogki440974771-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.82-android15-8-g076ac12bde16-ab13715361-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.89-android15-8-g0889fe95bb10-ab14402178-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.89-android15-8-g096cdb6ecefc-ab14358676-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.89-android15-8-g42db9ecb036b-ab14487600-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.89-android15-8-g5a0ffb447c1d-ab13771415-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.89-android15-8-g8e4be6b47e40-ab14134548-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.89-android15-8-gb99b4586a3ee-ab13754593-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.89-android15-8-gf4dc45704e54-abogki446052083-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |
| 6.6.92-android15-8-g3637f4904cf5-ab13944661-4k | `execution.stages/w1_attempts` 15→25 (sole differing field) |

**Golden re-freeze.** `native-doc-golden.sha256` regenerated from the NEW
capture: coverage extended from 51 to all 76 builtin releases (the 25 added
after the previous freeze are included so the tripwire covers every shipped
release; templates and shared confs remain excluded — they are not releases).
Fixture format unchanged and parser-compatible with `readGolden()`: one
`<release> <sha256-lowerhex>` pair per line, single-space separator, trailing
newline, no comment lines (the parser does not skip them; provenance lives here).

**Historical staleness (documented; non-blocking follow-up).** The frozen golden
was last valid at `fae103ab` (2026-09-27, wire v2 refactor). It had been
invalidated before batch 4 by known intentional pipeline commits — `d545b26a`
(flat waiter prio offset), `8ad312b5` (execution overrides out of exports),
`a9518142` (configurable kernel_phys_offset) — plus ~15 profile-addition
commits; at the OLD capture state (w1=15) zero of the 51 frozen hashes matched
current output. The JVM lock never executed because CI dispatch was blocked
(HTTP 422 throughout the window), so the staleness went unseen; the pipeline
lineage itself was device-debugged in the interim (trials 65–81 including the
Dec-20 winner v675 were built from this same state). Re-frozen 2026-12-30 with
the batch-4 delta audited field-exact above. A full field-level audit of the
`fae103ab`→pre-batch-4 drift window is deferred as a non-blocking follow-up.
