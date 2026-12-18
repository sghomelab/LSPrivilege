# Pass 6.5 summary — fake rt_mutex header consistency (walk-safe plant)

**Outcome.** The pass6.4 oops families (A: garbage `rb_leftmost` → `+0x38`
deref; B: `rb_insert_color` over inconsistent links; C: `rb_erase` chasing
SLUB freelist bytes) are addressed at the plant: the fake lock now carries a
**walk-safe, source-derived rt_mutex header + single-node tree** instead of
relying on memset-zero, and a post-plant integrity re-read aborts
(`PLANT_RECYCLED`) instead of triggering into garbage. Every constant was
verified against fetched android12-5.10 sources before hardcoding
(`RB_RED=0`/`RB_BLACK=1` from `rbtree_augmented.h`; qspinlock 0=unlocked;
`__rb_erase_augmented` case-2's exact two writes with `rebalance=NULL`;
`BUG_ON(w->lock != lock)`; the `[9]` owner-NULL clean exit). The spec's
"parent = rb_root address" hypothesis was wrong as it anticipated — the
derived single-node root encoding is `__rb_parent_color = NULL|RB_BLACK = 1`.

**Layout decision forced by the sources:** the walk's lock is the rotating
per-attempt slot, and `BUG_ON(w->lock != lock)` forbids a shared node — so
each slot gets its own node (0x2000 slots / 0x3A00 nodes, both in the free
zone of both payload layouts); the legacy page-base lock (multicast/TCP/
fallback) keeps a header pointing at the W0 waiter whose `+0x38 = fake_lock`
already satisfies the invariant. W1 flip words byte-identical.

**Commits pushed** (base `fb3c22d9` → remote head **`963513df`**):

| SHA | content |
|---|---|
| `a3adf094` | DIAGNOSIS10: verdict + full AOSP source citations/derivations |
| `98bf1147` | header/node writers (payload_builder) + planter (util.cpp) + plant-MATCH slot check + integrity probe + `STAGE:RTMXHDR` banner |
| `28c6151f` | `rt_mutex_plant_test` (tree-op simulation per lib/rbtree.c) + updated write_guard vectors |
| `963513df` | gate record (tree-op sim, cmp_disasm review, CI note) |

**Gates:**
- Host **29/29** — the gate's key test: bounds-checked byte-image simulation
  of the exact walk over the built plant (BUG_ON invariant; the erase's exact
  `*(TARGET)=VALUE` + `*(VALUE+8)=TARGET` writes and NOTHING else — family C
  proof; the re-insert's black-parent break with `rb_leftmost` untouched ⇒
  no wake at all — family B proof; RB_EMPTY_NODE pi_tree early-out;
  idempotent fresh-plant second walk; NULL/OOB counters clean).
- NDK arm64 (local toolchain present): exit 0, zero new warnings.
- `lint-tidy`: **3 = baseline**.
- `cmp_disasm` vs `fb3c22d9`: all six gated attack-path functions
  **shape-identical**; the changed functions' deltas decompose exactly into
  the plant/scan/probe code (`ldrb +205` = the byte-wise plant scan, `bl +6`
  = the new log lines) with **deposit stores 2→2** and the words[] table
  untouched.
- **CI workflow 456870031** (the authoritative compile gate — it is
  `workflow_dispatch`-only, dispatched run **50212433319** for the pushed
  head): **Build APK ✓ green (7m33s — the Kotlin + native compile gate,
  including R1–R6 and the pass6.5 plant)**, Build Extractor (Windows) ✓; the
  macOS extractor job failed with *"job was not acquired by Runner of type
  hosted… macOS arm64 capacity"* — pure infrastructure, it never compiled
  anything (it builds the Rust extractor, untouched by this pass). A
  `gh run rerun --failed` retry is in flight; if the macOS runner is still
  starved, that is an owner/infra finding, not a code failure.

**Next boot:** `STAGE:RTMXHDR plant_page=… root=… leftmost=… owner=0` per
attempt proves the plant landed in the source image; `lock_slot_zerocheck=ok`
now means "matches the plant" (the zero-window contract is superseded); a
`PLANT_RECYCLED field=… off=…` line + `reason=plant-recycled` abort = the
source-side half of the recycling evidence (the kernel-side half stays
invisible — no content readback exists, DIAGNOSIS10 §4); family-A/B/C oopses
with `PLANT_RECYCLED` absent implicate the kernel-side window (page recycling
or the pselect frame clobber), which is the next-precision frontier.
