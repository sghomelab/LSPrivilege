# Pass 11 — fail-closed predeposit unknown-veto + task-word reader seam audit (DIAGNOSIS23)

Branch `codex/pass11-failclosed-taskreader`, base `80e41fd9` (pass 10 head).
Kernel source of record: `/tmp/glk-src/aosp510/include/linux/sched.h` +
`/tmp/glk-src/aosp510/kernel/locking/rtmutex.c` +
`/tmp/glk-src/v510236_rtmutex_common.h` (android12-5.10.236, the device
kernel). Evidence: trial 76 field log
`/home/node/.openclaw/workspace-main/artifacts/gl-trace76.log`.

Outcome in two sentences. **(A) shipped:** the predeposit gate no longer
proceeds on a word it cannot NAME — an UNNAMED finding (`why=unknown`, null,
or any future unrecognized token) on a baseline prio word now VETOs the arm
with the identical UNSAFE skip mechanic, stamping
`verdict=VETO ... why=unknown-<word:016x>` carrying the actual unrecognized
word; NAMED findings (`image-indexed`/`user`) keep the pass7.2 wake-closure
downgrade and proceed (the trials-70/71/72 stall-safety contract), and every
other gate path stays bit-identical. **(B) audited, not built:** NO usable
live kernel-content read channel exists in this tree under the spec's
preference order (§3); the pass-10 task-side gate therefore STAYS DORMANT
(`kTaskSideReaderAvailable=false`), and the dormancy math is now pinned by an
executable vector (U5) instead of prose alone.

## 1. Trial-76 decode for pass 11 (the fired hole)

| Fact | Value | Note |
| --- | --- | --- |
| fired attempt's gate stamp | `WALKGATE arm_id=0 verdict=SAFE field=wake_task->pi_lock why=unknown src=predeposit` (log:37520) | the pass7.2 downgrade let it through — "could not verify, merely did not fail" |
| other SAFE-unknown passes | log:35688 / 36129 / 36529 / 36992 | same signature, four earlier armed attempts (all pass-9-era binaries) |
| fired attempt's page side | `DIAGNOSIS20 ... verdict=ok` (log:37521), `DIAGNOSIS21 entry=requeue hops=1 verdict=ok` (log:37522), sched_setattr entry ok (log:37808 — LAST LINE OF LOG) | page perfect; death inside the syscall (zero SYSPOST lines in 37k log lines) |
| recorded veto pattern | 12× `TRIGGER-GUARD ABORT reason=walk-replay-unsafe:wake_task->pi_lock` (log:27207-34960) + 14× `node->prio` | ALL lack the `why=` token ⇒ pre-pass7.2-era binaries accumulated in the same trace file (era split; see §1.1) |
| wake target identity | `WAKETASK va=ffffff803a49a000 task=ffffff802a79be80` (log:37792) | victim = `profile::slide_init_task()` class; slide_init_task() page offset 0xE80 pushes the +0x9EC pi_lock load past the modeled single-page image window → VA matches no region → `why=unknown`, val=0 (load misses never read a value) |

### 1.1 Era-split forensics (honest disclosure)

The pass-11 spec cites "13 `wake_task->pi_lock` vetoes"; the audit count in
this trace file is **12** (plus 14 `node->prio`). All walk-replay ABORT lines
predate the `why=` token that a3c607c0 introduced into the stamp, so they come
from PRE-pass7.2-era binaries mixed into the same log — the same era split
DIAGNOSIS22 §1 noted. The spec-required evidence (the `why=unknown` stamps and
the veto pattern they cite) stands regardless of the ±1 count discrepancy;
both numbers are recorded here rather than silently reconciled.

## 2. (A) The fail-closed unnamed-word rule

### 2.1 Rule change (`race/walk_replay.hpp`)

Three new helpers plus a refined veto:

- `walk_finding_named(why)` — the NAMED set is exactly
  `{"image-indexed", "user"}`: provenance tokens the replay attaches when it
  CAN classify what it loaded. Everything else — `"unknown"`, null, any
  future/unrecognized token — is UNNAMED. Fail-closed default: unnamed.
- `predeposit_unknown_veto(gv, node_prio)` — predicate selecting the stamp
  FORM (baseline word + not safe + WakeContinuation phase + unnamed why).
  The veto itself is baked into `predeposit_prio_veto()`; glue ORs this only
  to choose the stamp.
- `unknown_stamp_word(gv)` — the observed word: `gv.val != 0 ? gv.val : gv.va`.
  Store-miss findings carry the stored VALUE (the garbage word being stored —
  the trial-74 `0x5dd7376720` class); load-miss findings record val=0 by
  construction, so the stampable word is the unclassifiable ADDRESS (the
  garbage pointer's page — exactly what the kernel would fault around next).
- `predeposit_prio_veto()` last line becomes
  `return !walk_finding_named(gv.why);` — the wake closure downgrades ONLY
  named findings; an unnamed word STANDS and vetoes even on a baseline word.
  Non-baseline words still veto outright; non-wake findings still stand on any
  prio word; clean plants still proceed.

### 2.2 Glue (`race/threads.cpp`, predeposit WALKGATE site)

`gate_safe = !gate_veto` feeds the EXISTING abort chain unchanged: attempt
skipped, no CMP_REQUEUE_PI issued, deposit unconsumed, ROUTE_RETRYABLE step 22
(EBUSY return shape) re-sprays — "same mechanic as UNSAFE", bit-identical
control flow. Only the STAMP differs for the unknown case: `verdict=VETO` (new
token per the spec grammar) and `why=unknown-%016llx` of the stamp word. Named-
why proceeds print `verdict=SAFE` + the bare why exactly as before (pinned by
U4). `snprintf` glue-local; no CS-region code touched (plant_canary_test still
green). Consumer-side gate (:731-747, already fails closed via `walk_safe =
gv.safe`) untouched — (A) scopes to the predeposit site only.

### 2.3 Stall-safety contract (spec req #2, three regression cases)

| Case | Shape | Expected | Vector |
| --- | --- | --- | --- |
| recognized-clean baseline | safe replay, either baseline word | PROCEED (no veto, no stamp form) | U1 |
| recognized planted shape | baseline word + wake closure + NAMED why (`image-indexed`/`user`) | PROCEED (pass7.2 downgrade survives) | U2 + (d)/(iii)/B1 |
| unknown word | baseline word + wake closure + UNNAMED why | VETO + stamp carries the ACTUAL word | (i) flipped + U3/U3b |

Plus: (iii) closure matrix refined WHY-dependently (46 cases: every wake field ×
{unknown, image-indexed, user} × {template, sentinel, hot} + main-phase fields
+ future-token/null fail-closed pins); U3 end-to-end through the REAL replay
(device-shape factory: narrow image window at init_task's page base → pi_lock
load falls past the window → why=unknown, val=0, va stamped verbatim); U3b both
word-selection branches (store-miss value vs load-miss address, incl. the
trial-74 garbage formatting as `unknown-0000005dd7376720`); U4 bit-identical
named-why SAFE stamp; U5 the (B) dormancy math (§3.3).

### 2.4 Accepted trade-off: universal veto under CURRENT device geometry (disclosure)

Under the trial-76 device geometry EVERY armed attempt stamps
baseline + wake-closure + `why=unknown` (five logged SAFE-unknown lines, all
five arms of the fired attempt class). With (A) shipped, each of those attempts
now VETOs: the exploit will SKIP every attempt (ROUTE_RETRYABLE step 22 keeps
re-spraying; skips are free — no deposit consumed, no backend damage). It will
not FIRE until either (a) the model names those words (a reader lands, §3), or
(b) device geometry changes such that the pi_lock load resolves inside a
modeled region. This is the DIRECTED outcome — the spec's absolute directive
("never proceed on a word the gate cannot name") overrides firing frequency;
the alternative was a repeat of trial 76 (fire, then die inside the syscall).
Disclosed prominently per the spec's delivery policy.

## 3. (B) Reader-channel audit: NO usable live channel (evidence)

Spec preference order, examined in order. Verdict per candidate: none returns
kernel CONTENT at a kernel VA, and none is callable at the eager pre-fire
moment as a pure reader.

### 3.1 p0-profile readback (preference 1) — NOT a read path

- `support/util.cpp init_p0_profile()` (:239-244) only LOGS profile-derived
  constants — static data extracted by extract_rs at build time; it reads no
  kernel memory at runtime.
- `support/util.cpp open_memfd()` (:318-322) opens
  `/proc/<own clone-child>/mem` — the USER address space of OUR child (used by
  the kernelsnitch collision leak). Not kernel task_structs; wrong address
  space entirely.
- `memory/address_space.cpp` machinery (phys/slide/iomem cache) computes GEOMETRY
  (direct-map extent etc.) from `/proc/iomem` dumps — span arithmetic, no
  content reads.

### 3.2 CVE-2026-43499 backend read side (preference 2) — oracles, not readers

- `session/backend/cve_2026_43499_backend.cpp slide_prefetch_once()` (:522):
  PRFM latency oracle — returns a TIMING value (mapped vs unmapped), never
  memory content. Unusable as a word reader.
- `tlb_probe()` (:592): store/load timing oracle that WRITES `'k'` to the
  probed address — it MUTATES kernel memory; categorically unusable as a
  read primitive (and not allocation/syscall-free in the reader-contract
  sense).
- Backend verify paths observe procfs/getuid RESULTS (the victim 'M'/'C'
  verbs), not kernel contents at kernel VAs; perf-leak pipes likewise surface
  derived observations. kernelsnitch leaks ADDRESSES only (futex-wake timing +
  jhash arithmetic over candidate VAs — DIAGNOSIS6 audit: "Neither reads
  content").
- No kcore//dev/mem/process_vm_readv/ptrace users exist anywhere in the link
  (grep-audited this pass; same conclusion as DIAGNOSIS18 §3 / pregate.hpp:30-40,
  which documented this exact absence and the flip contract).

### 3.3 Presence-only fallback (preference 3) — rejected: stalls by construction

A presence-only reader CANNOT RETURN VALUES. Under the pass-10 rule engine
(`task_side_gate`), a reader that never returns a word marks EVERY subject
`value=unreadable` ⇒ `verified && !ok` on EVERY arm ⇒ UNIVERSAL VETO ⇒ permanent
stall — the exact class trials 70/71/72 prohibit and pregate.hpp:38-41 warns
about ("A strict fail-closed against a nonexistent reader would skip EVERY
page and the exploit would never fire again"). Vector **U5** now pins this math
executably: a lambda returning false forever drives the real `task_side_gate`
to `unreadable` on `wake_pi_lock`, and asserts `!kTaskSideReaderAvailable` —
dormancy is the CORRECT state until a content-capable reader lands. Additionally,
the victim subject is init_task-class (always mapped), so presence-only adds no
signal even where it would not stall. Per spec: "If NO usable channel: ship (A)
alone, gate stays dormant, report which primitives were examined." Done.

### 3.4 Offsets re-verified for the record (no code change)

`include/linux/sched.h:1018-1036` orders the pi block
`alloc_lock` → `pi_lock`(raw_spinlock_t) → `wake_q`/`wake_q_count` →
CONFIG_RT_MUTEXES: `pi_waiters`(rb_root_cached) → `pi_top_task` →
`pi_blocked_on`(rt_mutex_waiter *). Spacing cross-check (host-test mirrors in
`walk_replay.hpp`): 0x9EC(pi_lock,4B) .. 0xA00(pi_waiters.rb_node head) ..
0xA08(leftmost) .. 0xA10(pi_top_task) .. 0xA18(pi_blocked_on) — contiguous,
matching `runtime_struct_offsets.h` fallbacks. The PROFILE GETTERS remain the
runtime authority; since the flag stays false, no plumbing changes ship this
pass.

## 4. Reader-callability requirement (spec req #4) — future contract

No reader ships, so nothing to place at the eager pre-fire moment this pass.
When `read_task_word(task_va, off, out)` lands, its contract (pregate.hpp-style,
already documented at walk_replay.hpp:861-866): callable on the MAIN thread
before the critical section, allocation-free, pure memory reads (no syscalls/IO
inside the CS region — plant_canary_test's `[CRITICAL-BEGIN]` scan forbids any
addition there), failure returns false ⇒ `value=unreadable` fail-closed. Flip
`kTaskSideReaderAvailable=true` IN THE SAME COMMIT as the definition, with the
smoke vectors the spec lists (planted→ok, garbage→bad field+value, false→
unreadable) landing with it.

## 5. Verification battery

- Host suite: **34/34 PASS** (explicit 34-target rebuild against the edited
  header + per-binary runs; zero build failures). `cpp_link_probe_test`
  remains the documented gcc-14 stdint include_next environment exclusion;
  `host_attack_dataflow_test` likewise excluded per established practice —
  identical to baseline. Includes plant_canary_test's static `[CRITICAL-BEGIN]`
  scan: the pass-11 glue adds NO tokens inside the critical section (the
  unknown-veto decision compiles in the predeposit gate region, outside the CS).
- New/updated vectors: (i) flipped to VETO (device-shape baseline now fails
  closed); (iii) closure matrix refined why-dependently, 46 cases (incl.
  future-token/null fail-closed pins); U1 clean-baseline proceeds; U2 named-why
  planted shapes proceed; U3 end-to-end real-replay unknown-veto with verbatim
  word in the stamp (`why=unknown-ffffff802a79c86c` shape, val==0 load-miss);
  U3b both word-selection branches incl. the trial-74 garbage grammar
  `unknown-0000005dd7376720`; U4 bit-identical named-why SAFE stamp; U5 (B)
  dormancy math pin (presence-only reader ⇒ universal unreadable ⇒ flag must
  stay false).
- NDK build (`env -u CPLUS_INCLUDE_PATH -u C_INCLUDE_PATH -u CPATH
  ANDROID_NDK_HOME=/home/node/tools/ondk-r30.1 ... make -C src ghostlock`):
  exit 0; ZERO warnings beyond the documented `tcp_zerocopy_route.cpp:354/:381`
  pair (+ its "2 warnings generated" summary line); binary md5
  `10b7b774a14095a263611e77b911afa2`. Reference reproducibility: rebuilding
  `80e41fd9` in a scratch worktree reproduced the pass-10-recorded md5
  `667848fb0a15feef16e3288539881043` byte-exactly.
- clang-tidy (`make -C src lint-tidy`, clean env): non-zero exit via
  `-warnings-as-errors` on EXACTLY the 3 documented baseline findings
  (`kernelsnitch/utils.h:152`, `cve_2026_43499_backend.cpp:598/:661`); ZERO
  findings in pass-11 files.
- cmp_disasm vs `/tmp/gl-baseline-pass8`: verdict FAIL decomposes exactly into
  the pass-10-recorded tolerated classes — DIFF on the two instrumented
  functions only (`consumer_thread` 1500->2096, UNCHANGED from the pass-10
  state; `run_main_route_threads` 957->1402, +74 over pass-10's 1328 = the new
  veto glue); four attack-primitive functions LAYOUT-SHIFT-only
  (`owner_thread` 198, `waiter_thread` 1199, `do_kernel5_fake_lock_route` 174,
  `do_one_write` 137 — instruction counts identical to the pass-8 baseline
  report); multicast workers MISSING in both binaries (documented baseline).
- cmp_disasm vs a freshly built PASS-10 binary (`80e41fd9`) — the decisive
  isolation of the pass-11 delta: `consumer_thread` PRIMITIVE-SKELETON
  IDENTICAL (order + count, 42/42) and LAYOUT-SHIFT-only (2096 insns, address
  operands only); `owner_thread`/`waiter_thread`/`do_kernel5_fake_lock_route`/
  `do_one_write` LAYOUT-SHIFT-only with unchanged counts;
  `run_main_route_threads` DIFF 1328->1402 with a PURE single-site INSERTION
  of 5 primitives (1× snprintf stamp-format + 4× inlined strcmp from
  `walk_finding_named`) — zero deletions, zero reorders. Ordering invariant
  HELD: attack code vs preparation/reclaim order unchanged.
- Fire-sequence anchor dump (pass-11 binary, consumer_thread @ 0x374d8-0x37520):
  `bl snprintf` (arm stamp) -> `bl clock_gettime@plt` (t_arm) ->
  `bl sched_setattr_raw` -> errno load (`ldr w23,[x8]`) ->
  `bl clock_gettime@plt` (t_after) -> `bl gl_log` (SYSPOST) — sandwich INTACT,
  unchanged; the gate/veto booleans compile to pre-branch tests before the
  syscall region; zero syscalls added inside or around the CS.

## 6. Delivery state and assumptions (non-interactive-run disclosure)

**ASSUMPTION (stated per non-interactive-run policy):** the pass-11 spec's (B)
premise — an existing kernel-read channel — does not hold (§3, verified per
candidate in the spec's own preference order). Delivery therefore follows the
spec's explicit fallback branch: "(A) shipped alone, gate stays dormant."
The churn-task subject remains SKIPPED (identity 0 — no pre-fire userspace
identity source), the gap carried from pass 10 (§3 of DIAGNOSIS22); it closes
automatically when the reader lands and the glue gains a churn identity source.
Trial-76 evidence citation follows the audit counts (§1.1) rather than the
spec's recollection, with both recorded.

## 7. Files touched

- `src/core/race/walk_replay.hpp` — unnamed-word rule (+3 helpers, refined
  `predeposit_prio_veto`, doc blocks).
- `src/core/race/threads.cpp` — predeposit glue: unknown-veto stamp form
  (`verdict=VETO` + `why=unknown-<word:016x>`); abort chain unchanged.
- `src/core/tests/walk_replay_test.cpp` — vector (i) flipped to VETO, closure
  matrix refined why-dependently (46 cases), U1-U5 added.
- `DIAGNOSIS23.md` — this document.