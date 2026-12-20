# Playbook — Rooting a new phone with this exploit (diary of how marble was done)

**Purpose:** when asked to root another phone, follow this. It is the distilled diary of
how the POCO F5 (marble) was rooted on 2026-12-20 after ~80 trials. Estimated time when a
proven upstream fix exists: **one afternoon**, not months.

## Step 0 — Identify the phone (10 min)

- `adb shell uname -r` → exact kernel string, e.g.
  `5.10.236-android12-9-00003-gfb24cf99ad97-ab14313284`.
- `adb shell getprop ro.product.model` / `ro.product.device` → model + codename.
- SoC: `adb shell getprop ro.board.platform` or `cat /proc/cpuinfo` (e.g. SM7475, SM8475).
  **SoC matters as much as kernel string** — same kernel, different chip = different spray
  calibration (this bit us: 12S Pro and POCO F5 share the kernel string but not MM_PARTIALS).
- MIUI/stock ROM version; **never let the owner accept a system update** (it may close the
  CVE the exploit targets — for marble that's CVE-2026-43499).

## Step 1 — Search the proven path FIRST (the highest-leverage step)

**Do not start by building/tuning the exploit.** Search upstream + community for the exact
kernel string:

```
gh api -X GET search/issues -f q='"<kernel-string>" repo:LSPosed/LSPrivilege'
# also: web search the kernel string + "LSPrivilege" / "LSPosed" / "marble" / SoC
```

- Look for: PRs/Issues targeting the **same kernel string** (even different phones), and
  per-codename support threads (marble's was issue #1008).
- For each candidate PR: read the author's verification (which phone, which SoC, which
  kernel string). Prefer exact-string matches.
- **Marble diary:** PR #960 (LSPosed/LSPrivilege) — "fix(5.10): reach W2 on
  android12-5.10.236 (Xiaomi 12S Pro)" — exact kernel-string match, author JWJUN233233,
  branch `5.10-unicorn-fixes`. Its five fixes: (1) trigger_unlock handshake + CLOCK_REALTIME
  chain timeout (core bug: CLOCK_MONOTONIC deadline read as past by FUTEX_LOCK_PI on 5.10),
  (2) W2b fast-repair, (3) victim fds F_DUPFD>=320, (4) live init_cred promote,
  (5) profile fidelity incl. **global MM_PARTIALS 5→9 "measured for THIS device"**.
  Finding this PR cut the project from months to an afternoon. Owner prompt that triggered it:
  "Check the repo we forked from. There should be similar phones."

## Step 2 — Port the proven fix set (one build)

- Port the full fix set from the proven PR (not a subset — the fixes are interdependent).
- **Audit every "measured for THIS device" / SoC-specific value in the diff** against the
  target SoC. Global constants calibrated on the author's chip are per-SoC data wearing
  code's clothes. Marble: MM_PARTIALS 9 (SM8475) broke SM7475's mm leak; 5 was correct.
  Evidence pattern: `mm_struct leaked=0xffffffffffffffff` + `prepare_kernel_page retry`
  loop = wrong spray calibration; real `0xffffff8...` addresses = right.
- Keep any existing safety gates for now; expect to revisit them in Step 4.

## Step 3 — Trial + trace loop (expect ~2–4 device runs)

- Build: `./gradlew :app:assembleRelease -x buildGhostlockExtract` (reuse libextract.so).
- Owner runs it; **every run ends with a trace pull**:
  `adb -s <serial> pull /data/local/tmp/gl_trace.log gl-traceNN.log`.
- Decode the NEW run (last `STAGE:exploit_start` section… or the section matching the
  owner's report — check timestamps; a post-reboot failure can be the last section).
  Key lines, in order of the pipeline:
  1. `[spray] mm_struct leaked=` — real address vs `0xffffffffffffffff`.
  2. `prepare_kernel_page retry` — recovery vs stuck loop.
  3. `WALKGATE arm_id=.. verdict=..` — SAFE/UNSAFE/UNVERIFIED/VETO + `why=` token.
  4. `CMP_REQUEUE_PI ret=` — **the exploit actually entered the kernel** (0 fires = blocked
     before it).
  5. `trigger_unlock` / handshake events — upstream fix engaged.
  6. `W1VERIFY/W2VERIFY outcome=achieved|not_achieved check=...` — the two writes.
  7. `handoff: root script` + `root shell worker pid=` — root worker started.
- **W1 is stochastic (~20–25% success per attempt; failed runs panic+reboot by design** —
  same as the upstream author's phone. Tell the owner this before every trial batch.)

## Step 4 — Remove OUR blockers, not the exploit's (the subtle part)

Our tree has safety gates the upstream build doesn't. When a gate vetoes **100%** of arms
(e.g. marble's pass-11 unknown-word veto: kernel always wakes one real task —
`slide_init_task` — whose pi fields are outside the modeled window; no live kernel-content
reader exists), the gate is the failure, not a protector. Make it **advisory**
(stamp-only, never veto) — keep the log, keep the ABORT chain reachable for a future
reader. Marble: `kWalkGateAdvisory = true` (pass 12b). After that, the phone runs the same
code path as the proven phone.

## Step 5 — Verify root (owner side, 30 s)

- KernelSU app: **"Working"** + green check (jailbreak mode = LKM-loaded kernelsu.ko,
  expected for stock kernels; version shows `32767-7 Custom LKM`).
- Termux: `su` is NOT in PATH — use `/data/adb/ksu/bin/su -c id` → expect `uid=0(root)`.
  Grant the request in KernelSU → Superuser; then
  `su -c "ln -sf /data/adb/ksu/bin/su /data/data/com.termux/files/usr/bin/su"` for convenience.
- **Root Checker Basic gives false negatives for KernelSU** (looks only for Magisk-style su).
- Root does NOT survive reboot — re-run the exploit per boot.

## Step 6 — Contribute back (credit + community)

- Comment on the upstream PR/issue used, with device + kernel string + SoC + evidence lines
  (marble: https://github.com/LSPosed/LSPrivilege/pull/960#issuecomment-7884636214).
- Open a small upstream PR for any SoC-specific correction (e.g. per-profile `mm_partials`),
  with trace evidence in the description — durable author credit.
- Commit a per-device record to our repo: `docs/development/<date>-<codename>-root-achieved.md`
  (winning build, commit, trace signature, lessons).

## Diary — marble (POCO F5), 2026-12-20 (condensed)

| time (SGT) | action | outcome |
|---|---|---|
| trials 1–77 | original exploit built + tuned; one structural block per trial (walk crash, gates, unknown-veto) | never reached root; each trial's trace named the next block |
| 14:3x | owner: "check the repo we forked from, similar phones" | found PR #960, exact kernel-string match, 12S Pro (SM8475) |
| ~15:00 | pass 12: port all 5 PR#960 fixes (commit `698e9ab6`) | trial 78: `mm leak=0xffffffffffffffff` — new regression |
| ~16:50 | decoded trace78: MM_PARTIALS 9 (SM8475) broke SM7475 spray | pass 12a: revert to 5 (commit `d36c58dd`) |
| ~17:20 | trial 79: leak recovered (real addrs) but 9/9 WALKGATE VETO — gate starves requeue | pass 12b: gate advisory (commit `3e3bdfd6`) |
| ~17:35 | trial 80 (v675): **CMP_REQUEUE_PI fired 3×, W1 achieved on attempt 1, root worker ran** | KernelSU "Working [Jailbreak mode]" |
| 17:54 | owner: "Yes !! i have root" | **ROOT ACHIEVED** |
| 17:59 | posted upstream comment on PR #960 (MM_PARTIALS SoC-specific) | comment `7884636214` |

**Winning config:** v675 = commit `3e3bdfd6` on `codex/pass12-pr960-port`.
**Winning-run signature:** requeue fired, W1 `outcome=achieved`, handoff worker pid,
kernelsu.ko loaded. (W2 "fast repair failed" after 15 rounds did NOT block root.)

## Reusable facts (do not re-derive)

- CPU pair **0,1** must be set after fresh install (per phone).
- Trace path on device: `/data/local/tmp/gl_trace.log` (pull after EVERY run).
- No live kernel-read primitive exists in the tree (`kTaskSideReaderAvailable=false`,
  `kPageReaderAvailable=false`) — DIAGNOSIS23. Gates that depend on one are structurally blind.
- One OpenCode session per project: `ses_d7e75b3f6ffeFdr8xjQrqdGsxR` (ghostlock).
- Owner on Windows CMD: one clear command at a time; minimize round-trips; no
  grep/head/awk for the owner; files land in `artifacts/` when uploaded via chat.
- W1 ~20–25% per attempt; reboots are expected on failed runs.
