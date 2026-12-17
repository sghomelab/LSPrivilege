# Pass 6 — crash #11 root cause: zero-page poisoning (marble / 5.10.236)

## 1. Device evidence (pass5 trial, pass5 head `cd8c4eb7`)

Single run on marble 5.10.236 (owner transcript `artifacts/pass5-trial1.txt`):

1. Route completed clean (`clean=1/1 success=1`, T+5016ms), `[+] SELinux permissive`
   reached.
2. Write guard allowed every induced write (`class=image`/`sprayed`; zero write-side
   aborts).
3. Unwind worked as designed: wait/target futex clean; **chain_futex stuck** —
   word=2147508095 (0x80005F7F, dead-owner tid + private bit),
   `FUTEX_UNLOCK_PI` from the main thread → **EPERM (errno=1)**: a non-owner
   cannot unlock a PI futex. Fail-closed worked —
   `escalation=skip stage=w2 mode=abort reason=futex-unwind-failed`, exit code 1,
   **no W2/W3 writes ever issued**.
4. **~0.5s after route completion the userspace collapse cascade began anyway**:
   system_server (pid 2268, android.display tid) Fatal SIGSEGV fault addr
   **0xffffffd4**; m.android.phone HeapTaskDaemon fault **0x12**; then every newly
   spawned process dies at loader init (sigaction+348 / libc exit+28 tombstones
   ~every 5s through end of capture).
5. Kernel dmesg CLEAN throughout (no panic/oops/stall/lockup) — kernel control
   flow healthy; the poisoning is in MEMORY CONTENTS.
6. Owner-confirmed: the controlled exit (code=1) did NOT save the system;
   degradation continued (~2.5 min of service-start failures and crash loops)
   until the screen went blank (~20:38 SGT, full halt). Two exploit attempts in
   one boot; both routes completed cleanly and reached permissive — the app
   process survived each (its pages were already faulted in), while freshly
   spawning processes kept dying.

## 2. Root-cause derivation (crash #11, high confidence)

The race's lock-word + waiter-enqueue stores land in `empty_zero_page + 0x40*n`
(the GL lockzero slots). **`empty_zero_page` is the source page for every
userspace zero-fill fault** (.bss/.data). After the race, any process touching a
freshly-zeroed page receives waiter-node/tree bytes instead of zeros → field
accesses at small offsets fault (0x12, 0xffffffd4 match exactly) → loader-init
deaths cascade system-wide.

* **Escalation-independent** — tonight proved it: the cascade ran with
  escalation skipped (W2/W3 never started).
* **Timing-exact** — onset = route completion (the walk's enqueue stores).
* **Explains the common post-route phase of all eleven crashes.**
* **Why pass 5 missed it** — the zero page sits inside the admitted image span:
  membership was checked, *sharedness* was not.

Related residue: `chain_futex` left dead-owner-locked (§3.3) — that one was
caught by the pass5 unwind (fail-closed), while the zero-page poisoning was
not caught at all.

## 3. Pass 6 changes

### 3.1 Zero-page hard-reject class (`attack/write_guard.hpp`,
`session/exploit_session.cpp`)

Any target overlapping `[zero_page_base, zero_page_base+0x1000)` is
`class=zero-page`, ALWAYS rejected (`reason=zero-page-shared`), fail-closed
(`mode=abort` line, write never issued). Ordering: the check runs **before**
every admit (zero-va → **zero-page** → sprayed → image → struct proof →
direct-map → other) — a zero-page target can never be admitted as `image` or
`sprayed`. The base is the resolved `empty_zero_page` alias
(`ExploitSession::classify_write` feeds it in; `zero_base=0` disables the class
on profiles without the symbol). Overflow-free overlap test: reject a target
starting inside the page or a span reaching into it. Host vectors in
`src/core/tests/write_guard_test.cpp` (precedence over image/spray/proof, page
boundaries, disabled class, pass5 hierarchy regression).

This is the net that would have caught crash #11 from the logs alone: the old
lockzero deposits now trip `pselect deposit_check ... class=zero-page
mode=reject` and `mode=abort va=... class=zero-page reason=zero-page-shared`.

### 3.2 Eviction: the lock/enqueue backing moves to the sprayed page
(`route/select_stack_route.cpp`, `attack/write_guard.hpp`)

The fake-lock word and its waiter-enqueue slots now live on the **proven sprayed
payload page** (`class=sprayed`, inside the spray span the guard already
admits) — `attack::spray_lock_slot(page_base, slot)`:
**base `+0x2000`, stride `0x40`, dirty span `0x20` per slot**, rotation 64.

Why `+0x2000` and not the spec example `+0x500`: the example floor holds, but
the stamped payload map reaches further than `+0x500`:

| region (offset from `heap.current.base`) | select/compact layout | TCP fallback layout |
|---|---|---|
| old fake lock zeros | `+0x000..+0x020` (kLockOffset 0xe80 − δ) | `+0xe80..+0xea0` |
| tree value / relink 2nd write | `+0x100 / +0x108` | — |
| fops table | `+0x100..+0x200` | — |
| cred copy (W2) | `+0x200..+0x300` | `+0x6800..+0x6900` |
| fake waiter (w0) | `+0x300..+0x370` | `+0x1180..+0x11e8` |
| right/left nodes | `+0x3c0..+0x400` | — |
| fake task | `+0x400..`**`+0xd40`** (pi_blocked_on +0x938) | `+0x5800..+0x6140` |

(`δ = −SKB_DATA_DELTA = 0xe80`; 5.10.236 profile task stamps reach
pi_top_task `+0x890`, the compile-time worst case `+0x938`.) `+0x500` collides
with the fake-task stamps; `+0x2000` sits in the free zone shared by **both**
layouts (`[+0x11e8, +0x5800)`), clears the mm-template residue zone at the page
base (crash #9) and stays on the first ORDER3 chunk (`+0x2AD0` end for the
44-slot budget `< 0x8000`).

* **W1 flip semantics unchanged** — the byte0 store to `request->target`
  (`selinux_state` alias) is exactly as before; only the lock/enqueue backing
  moved (deposit words `lock`, both the compact 5.10 and 6.6 layouts).
* **Slot budget fail-closed as-is** — 44 slots < 64-slot rotation, route fails
  cleanly (`pselect lockzero slot budget exhausted`) instead of reusing a
  dirty slot.
* `mode=guard` safety net kept on the pass4 pattern: an out-of-span candidate
  falls back to the legacy fixed stamp and reports (not fatal). The
  `pselect lock_target` keys are preserved (`mode= lock= fake_lock= tree_pc=
  tree_left= task= lockzero_used= img_base= img_end=`); **values reflect the
  new backing** — `mode=slot` (new default), `mode=spray` (legacy
  `GL_SEL_LOCKZERO=0`), `mode=guard` (fallback). The pass4 guard warning's keys
  (`mode=guard zero= span=[..`) are preserved with `zero=/span=` now describing
  the slot candidate and the sprayed-page span.
* Legacy escape: `GL_SEL_LOCKZERO=0` restores the fixed `fake_lock` stamp
  (unchanged behavior for profiles that never used the zero page).

### 3.3 `chain_futex` restorability (`race/threads.cpp`)

The waiter's `FUTEX_UNLOCK_PI` hands `chain_futex` to the owner thread via PI
handoff; the owner used to **exit while holding it**, leaving a dead-owner word
(observed `0x80005F7F`) that nobody can clear — a non-owner
`FUTEX_UNLOCK_PI` returns **EPERM** (observed errno=1). The owner now releases
`chain_futex` unconditionally before exiting (GL_KEEP_LOCK only ever gated
`target_futex`), logged as `owner chain_futex release ret=%ld errno=%d`.
The pass5 unwind stays a **verifier**: expect `before=0 clean=1` on all three
words; skip-and-report is kept for any word still nonzero.

## 4. Expected next-boot log shape

PASS5 keys are all preserved (`pselect lock_target … lockzero_used=
img_base= img_end=`, `pselect deposit_check … va= len= class=`, write-map
`=== <stage> ===` lines with `va=/len=/class=`); everything is mirrored to
logcat (tag `GhostLock`). New/changed values: `lock_target mode=slot`,
`lock=` = `base+0x2000+0x40*n`, `owner chain_futex release ret=0 errno=0`.

**SUCCESS signature** (in order):

1. `pselect lock_target mode=slot lock=<base+0x2000..> … lockzero_used=…` — no
   `mode=guard`, no `class=zero-page` anywhere in the deposit checks.
2. Route completion as before (`clean=1/1 success=1`, `[+] SELinux permissive`).
3. After the race: `owner chain_futex release ret=0 errno=0`, then the unwind
   verifier reports all three words clean:
   `unwind futex=wait_futex before=0 clean=1`,
   `unwind futex=target_futex before=0 clean=1`,
   `unwind futex=chain_futex before=0 clean=1`.
4. Escalation **PROCEEDS past w2**: W2 chain lines (`spawn`, VR tag clear, cred
   write, verify), then W3, then handoff lines.
5. Phone stays healthy: **no zygote/system_server signal-11 storm**, no
   loader-init tombstone cascade, no blank-screen halt.
6. Root shell lands.

**FAILURE signatures per stage:**

| signature | meaning | next action |
|---|---|---|
| `deposit_check … class=zero-page mode=reject` + `mode=abort … reason=zero-page-shared` | some target still aims at the zero page (eviction miss) | abort is correct behavior; read `va=` to identify the word |
| `pselect lock_target mode=guard …` | slot fell outside the spray span (should be impossible) | report-not-failure; treat as layout drift |
| `unwind futex=chain_futex before=<nonzero>` or `owner chain_futex release ret=-1 errno=…` | owner release failed (handoff not complete / exotic race) | escalation correctly skipped; capture both lines |
| `escalation=skip stage=w2 … reason=futex-unwind-failed` | any word still stuck | no W2/W3 writes issued (fail-closed holds) |
| route clean + permissive + **no userspace collapse** but W2 verify fails | escalation-side, not memory poisoning | W2 retry path (unchanged) |
| collapse STILL follows a clean, fully-logged run with restored PI words | zero-page hypothesis falsified; H-B residue narrowed | escalate to owner; kernel-object state behind service startup |

Contingency (spec): if the evicted layout breaks route success (W1 flip fails),
try **ONE** alternative offset layout (e.g. `+0x3000`); if still broken, STOP —
design decision goes to the owner.

## 5. Verification evidence

* Host tests (`build/host-test/*_test`): **25/25 pass** — 24 pass5 suite +
  `write_guard_test` (zero-page reject + eviction layout vectors). The 2
  pre-existing non-building x86 binaries are unchanged
  (`tcp_zerocopy_route_test` aarch64 `yield` asm; `cpp_link_probe_test`
  missing `cc1`).
* NDK arm64 (`make -C src ghostlock`): exit 0, **zero warnings in touched TUs**
  (`write_guard.hpp`, `exploit_session.cpp`, `select_stack_route.cpp`,
  `threads.cpp`); only the 2 pre-existing `tcp_zerocopy_route.cpp`
  sign-conversions.
* `make -C src lint-tidy`: **3 findings = pass5 baseline, byte-identical
  lines** on a fresh `e8794062` baseline build (`utils.h:152`,
  `backend.cpp:570`, `backend.cpp:633`; the `+6` vs the pass5 §6 record is
  `6291637e`'s line shift — `backend.cpp` is untouched by pass6).
* `tools/cmp_disasm.py` vs fresh `e8794062` build (same toolchain):

  ```
  DIFF owner_thread: instruction count base=74 cur=98
  LAYOUT-SHIFT waiter_thread: 1129 instructions, 22 annotated address operands differ
  LAYOUT-SHIFT consumer_thread: 346 instructions, 6 annotated address operands differ
  LAYOUT-SHIFT run_main_route_threads: 561 instructions, 30 annotated address operands differ
  LAYOUT-SHIFT do_kernel5_fake_lock_route: 174 instructions, 8 annotated address operands differ
  LAYOUT-SHIFT do_one_write: 137 instructions, 3 annotated address operands differ
  MISSING multicast_owner_worker: base=False cur=False
  MISSING multicast_waiter_worker: base=False cur=False
  ```

  Review of the annotated differences:

  * All LAYOUT-SHIFTs: instruction shape identical, only symbol/address
    operands differ (the usual LTO data-layout shift). `do_one_write` is now
    shape-equal (pass5's classify change is in both builds).
  * `owner_thread` DIFF (+24 insns) — reviewed instruction by instruction
    (normalized diff, 74 = 74 pre-existing + 24 added): the added tail is
    exactly the designed chain release. Machine order at the exit path:
    `getenv(GL_KEEP_LOCK)` → `cbnz` skip → `syscall(__NR_futex=98,
    &target_futex, FUTEX_UNLOCK_PI=7, …)` (the pre-existing guarded release) →
    `*errno=0` → `syscall(98, &chain_futex, 7, …)` (new unconditional release)
    → `gl_log("owner chain_futex release …")` → `return 0` with the unchanged
    epilogue. The `getenv` branch is a fall-through inversion of the base's
    `cbz` (semantically identical); the cold tail after `ret` (lock-target
    error path) is byte-identical. No prep/race/recovery ordering changed.
  * `MISSING` multicast workers: absent in **both** builds (LTO-internalized,
    parity, as in pass4/5 — the script counts these as failure).
  * Gate verdict: reviewed/annotated difference, satisfied.

* New host vectors: `write_guard_test` (§3.1) — zero-page precedence over
  image/spray/proof admits, page-boundary negatives, disabled-class fallback,
  pass5 hierarchy regression, and the eviction layout check (slot run of the
  44-slot budget disjoint from every stamped region of both payload layouts,
  inside the sprayed span and the first chunk, rotation never wraps under the
  budget).

Note: the deposit checks in `select_stack_route.cpp` are `#if defined(__ANDROID__)`
— host tests cannot cover that TU's route body; it is NDK-build-verified
(zero warnings) and device-gated at the next boot.

## 6. Core attack code review record (AGENTS.md 核心攻击代码审查)

Scope: the touched code and its resource-lifetime closure only.

### 6.1 Core-code marking

| class | function | prep / lifetime / recovery code touched |
|---|---|---|
| exec funnel | `classify_write_target` / `ExploitSession::classify_write` | new zero-page class, first-match before all admits |
| route deposit prep | `select_stack_build_fdsets` | lock word backing (both layouts) → `spray_lock_slot`; target words unchanged |
| race lifecycle | `owner_thread` exit | new terminal release of `chain_futex` |
| cleanup boundary | `unwind_pi_state` (unchanged) | now verifies `before=0 clean=1` as designed |

### 6.2 Ownership & lifecycle trace (Rust-style)

| object | created / acquired | owner | borrowers | access window | termination | releaser |
|---|---|---|---|---|---|---|
| `chain_futex` word | `PiRace` field | waiter (LOCK_PI) → **owner (PI handoff at waiter's unlock)** | waiter (pre-handoff), owner (post-handoff), unwind (read-only verifier) | race start → owner exit | **owner releases before exit (new)** | owner via `FUTEX_UNLOCK_PI` (kernel refuses non-owner — EPERM observed) |
| `target_futex` / `wait_futex` | `PiRace` fields | owner / waiter | same pattern | race window | existing exits + unwind verifier | owner/waiter (unchanged) |
| lock slot area `base+0x2000+0x40n` | stamped zero spray at page prep | sprayed page (session heap, borrowed kernel page) | walk trylock + dead-node enqueue (kernel writes) | one route invocation | never reused (fresh slot; budget fail-closed) | n/a (page lifetime unchanged) |
| zero page | kernel global | kernel | **nobody anymore** (hard-reject class) | — | — | — |
| `WriteTargetVerdict` | stack local per funnel | its frame | caller | call duration | return | none (value) |

Ownership kinds unchanged from pass5 except in one place: `chain_futex` now has
an explicit **transfer** (waiter → owner via PI handoff) with a matching
release at the owner's termination point — previously the transfer existed but
the release did not, which is the crash #11 residue.

### 6.3 UAF check

Pass 6 allocates/frees nothing new. The zero-page class *removes* a write
target (fail-closed) rather than changing lifetimes. The lock-slot area
replaces one shared-write region (zero page) with another (our own sprayed
page) inside the same write window; the exploit-primitive exception is not
extended to any auxiliary object — no buffer, mapping or sync resource
lifetime changed.

### 6.4 Termination points & cleanup order

* New terminal release: owner `chain_futex` unlock, strictly **before thread
  exit** and after `owner_stop` (the race is over; the waiter has already
  handed off and exited). The pass5 unwind boundary (post-join, pre-W2) is
  unchanged and now observes `before=0`.
* The early-stop owner path (before `owner_started`) never takes `chain_futex`
  and correctly does not release it.
* Existing prep/recovery order (`prepare_good_kernel_page` → route →
  `discard_prebuilt_page`; `spawn_victim` → `kill`/`waitpid`) untouched —
  verified in the `do_one_write` disasm (shape-equal) and `select_stack`'s
  deposit order (target words byte-identical, only the lock word's value
  source changed).

### 6.5 Disassembly order verification

See §5 `cmp_disasm` review: `owner_thread`'s added block reads
`gl_keep_lock gate → target unlock (unchanged) → chain unlock → log → return`;
the deposit prep keeps its check-before-store order (pass5 `check_deposit_word`
calls unchanged, now emitting `class=zero-page` on a stale target); attack code
vs preparation/recovery relative order unchanged.

### 6.6 Stage/flow diagram (authoritative; supersedes DIAGNOSIS3_PASS5 §8.6)

```mermaid
flowchart TD
    subgraph stages [backend run<M> stage sequence]
        setup[run_setup] --> w1["w1: SELinux route + W1b repair"]
        w1 --> ownerexit["owner_thread exit:<br/>UNLOCK_PI target_futex (GL_KEEP_LOCK gated)<br/>UNLOCK_PI chain_futex (always)"]
        ownerexit --> gate{"unwind_pi_state (verifier):<br/>wait/target/chain futex == 0?"}
        gate -->|"before=0 clean=1 ×3"| drain[attack::slab_drain]
        gate -->|"word stuck"| skip["escalation=skip stage=w2<br/>mode=abort reason=futex-unwind-failed<br/>return Failed"]
        drain --> w2["w2 chain: spawn → VR tag clear → cred write → verify"]
        w2 --> w3["w3: flags/mode writes + seccomp probe"]
        w3 --> handoff[frontend root_child handoff]
    end

    subgraph funnels [every kernel write passes a fail-closed funnel]
        st["stage target build<br/>(child_task + known offset)"] --> pre{"classify:<br/>zero-va → ZERO-PAGE → sprayed →<br/>image → struct proof → direct-map"}
        pre -->|"zero-page"| stop["class=zero-page<br/>mode=abort reason=zero-page-shared<br/>no write issued"]
        pre -->|other reject| stop
        pre -->|allow| zc{"lock-slot zero-check (pass6.1):<br/>source windows all zero?"}
        zc -->|"fail ×4"| stop2["mode=abort<br/>reason=lock-slot-nonzero"]
        zc -->|ok / next fresh slot| dep{"select deposit:<br/>8 word checks"}
        dep -->|"lock word → sprayed slot<br/>(base+0x2000+0x40n)"| race["PI race → induced stores<br/>(W1 flip target unchanged)"]
        dep -->|reject| fail37["route fail(37):<br/>no fd_set, no pselect, no walk"]
    end

    w1 -.-> st
    w2 -.-> st
    w3 -.-> st
```

## 7. Commits

(branch `fix/pi-layout-5.10.236`, on top of pass5 head `e8794062`)

* `3b19574c` — wip checkpoint: zero-page reject class + test (build green)
  (§3.1 + `spray_lock_slot` helper + `write_guard_test`)
* `f991cb0d` — fix(attack): evict the fake-lock backing off empty_zero_page
  (§3.2: `select_stack_route.cpp`, both layouts)
* `0974030c` — fix(race): owner thread releases chain_futex before exit (§3.3)
* this documentation commit — §1–§6 (evidence, derivation, review record)
