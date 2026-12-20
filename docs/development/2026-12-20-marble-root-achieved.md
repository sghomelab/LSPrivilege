# 2026-12-20 — Marble (POCO F5) root achieved

**Status: ROOT ACHIEVED.** Owner confirmed working root (KernelSU "Working [Jailbreak mode]",
`su` functional in Termux) on 2026-12-20 17:54 SGT.

- Device: POCO F5 / marble, SM7475, `5.10.236-android12-9-00003-gfb24cf99ad97-ab14313284`, MIUI OS3.0.4.0.VMRMIXM.
- Winning build: **v675 (pass 12b)**, commit `3e3bdfd6`, branch `codex/pass12-pr960-port`.
- Winning-run signature (gl-trace80 §line 62048): `CMP_REQUEUE_PI` fired 3x (first time across
  all 80 trials), `W1: SELinux outcome=achieved` on attempt 1 (previously always 15/15
  `not_achieved`), root handoff worker loaded `kernelsu.ko` → jailbreak mode.

## What worked — the 80-trial wall, three trace-verified steps

The project spent trials 1–77 building and tuning an original exploit against this kernel,
hitting one new structural block per trial. The turn came from upstream research
(owner prompt: "check the repo we forked from, there should be similar phones").

### Step 1 — Port upstream PR #960 (pass 12, commit `698e9ab6`)

`LSPosed/LSPrivilege` PR #960 ("fix(5.10): reach W2 on android12-5.10.236",
Xiaomi 12S Pro, **same kernel string as marble**) had already reached root. Its five fixes:

1. `PiRace::trigger_unlock` handshake + CLOCK_REALTIME chain timeout (core bug: a
   CLOCK_MONOTONIC deadline interpreted as past by FUTEX_LOCK_PI on 5.10).
2. SelectPolicy W2b fast-repair.
3. Victim fds `F_DUPFD >= 320`.
4. Credential promotes LIVE `init_cred`.
5. Profile fidelity: **`MM_PARTIALS 5 → 9`** (global constant, "measured for THIS device"),
   cred `0xa8` refcount, pin_to_core cpu0 fallback.

### Step 2 — Revert the SoC-specific spray constant (pass 12a, commit `d36c58dd`)

Porting the PR as-is broke the early mm-struct leak step on marble (trial 78):

```
[spray] mm_struct leaked=0xffffffffffffffff   ← "not found"
[-] KernelSnitch mm_struct leak failed
[-] prepare_kernel_page retry 3/4             ← loops, never recovers
```

`MM_PARTIALS = 9` was calibrated on the 12S Pro (SM8475). Marble (SM7475) is tuned to `5`
(trials 66–77 all used 5 and leaked real addresses, e.g. `0xffffff8827c6e900`). Reverting the
single line `MM_PARTIALS 9 → 5` restored the leak step (trial 79: real kernel addresses,
`page ffffff881b7c0000`). **Correction filed upstream:**
https://github.com/LSPosed/LSPrivilege/pull/960#issuecomment-7884636214

### Step 3 — Walk gate to advisory mode (pass 12b, commit `3e3bdfd6`)

With the leak step fixed, trial 79 showed the run reaching the pre-requeue walk gate 9 times,
all `verdict=VETO why=unknown-<word>` — the pass-11 fail-closed unknown-word veto blocked
100% of arms (the kernel always wakes one real task, `slide_init_task`, whose pi fields are
outside the modeled window; no live kernel-content reader exists, see DIAGNOSIS23). The
upstream handshake can only take effect **through** a fired `CMP_REQUEUE_PI`, which the veto
starved. `kWalkGateAdvisory = true` makes the gate stamp-only (log retained, never vetoes),
restoring the ABORT chain when the flag is false. Trial 80: requeue fired, W1 achieved, root.

## Lessons

1. **Search the proven path before building your own.** The upstream PR targeting the exact
   kernel string existed all along; finding it cut what would have been several more months
   of incremental gate-building to one afternoon. "Check similar phones in the original repo"
   was the highest-leverage prompt of the project.
2. **Port SoC-specific tuning as data, not code.** A global constant "measured for THIS
   device" is a per-SoC calibration. Porting it blind regressed a step that was already solved.
   Audit every "measured" value in a ported diff against the target SoC.
3. **Fail-closed gates must have an off switch when they block 100%.** A safety gate that
   vetoes every arm is not protecting the run — it is the failure. Distinguish "gate caught a
   real hazard" (proceeding arms crash) from "gate is structurally blind" (kernel behavior
   outside the model window, no reader to model it). Advisory mode (stamp, never veto) is the
   right state for the latter while evidence accumulates.
4. **The log must name the next fix.** Durable per-step logging (WALKGATE verdicts,
   `mm_struct leaked=`, `outcome=` verify lines, `CMP_REQUEUE_PI` fires) made each of the
   three fixes aimable from one trace pull instead of trial-and-error.
5. **Root is per-boot on this exploit.** The handoff worker loads `kernelsu.ko` at exploit
   time; reboot removes it. ~1-in-4 per-boot success; failed runs panic+reboot by design
   (same as the upstream 12S Pro build). Permanent root requires a custom kernel (future).
6. **Root Checker Basic is a false negative for KernelSU** (looks only for Magisk-style su).
   KernelSU's `su` lives at `/data/adb/ksu/bin/su` — link it into Termux:
   `su -c "ln -sf /data/adb/ksu/bin/su /data/data/com.termux/files/usr/bin/su"`.

## Repro (per boot)

1. No system update on the phone (closes CVE-2026-43499 permanently — the exploit target).
2. Fresh install: set CPU pair to 0,1 in the app.
3. Run the exploit (v675+). If it reboots: run again (~25% per attempt).
4. On success: KernelSU app shows "Working [Jailbreak mode]"; Termux `su` via
   `/data/adb/ksu/bin/su` (grant in KernelSU → Superuser).

## Open items

- Custom kernel for permanent root (owner decision).
- CI: GitHub Actions 422 on `sghomelab/LSPrivilege` — re-enable in repo Settings → Actions.
- PR #53 (`NurLogic/nurlogic-devflow`) — owner merge gate, unchanged.
