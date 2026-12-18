# Task: diagnose + fix consumer-thread CPU pinning regression in LSPrivilege fork

## Repo state
- Working dir: /tmp/gl-path2/gl-build (git repo, remote origin = https://github.com/sghomelab/LSPrivilege.git)
- Current branch: path2-cupid-fixes @ ad5521a7 (filipnavara's five select_stack fixes applied on top of PR #721 head 7f07ca57, minus a cupid-specific devinfo block)
- Create a NEW branch from path2-cupid-fixes named `fix/consumer-pinning`, do all work there. Do NOT touch path2-cupid-fixes or main.

## Observed bug (device evidence, POCO F5 / marble, kernel 5.10.236-android12-9, HyperOS 3)
- App binary built from path2-cupid-fixes logs at startup: `consumer thread running on cpu=5`
  (emitted in src/core/race/threads.cpp, consumer_thread(), immediately after kernel::pin_to_core(race->consumer_cpu)).
- Profile config requests recommended_cpus {main=0, consumer=1} (see src/core/session/runtime_config.cpp init_cpus).
- The PRE-patch build (base commit 7f07ca57) logged `consumer thread running on cpu=1` — pinning worked.
- The patched build consistently lands on cpu=5 (a big/prime core) across multiple boots.
- Every exploit attempt then fails identically inside the shared race stage (PiRace::run) with CMP_REQUEUE_PI errno=35 (EAGAIN) before route-specific code executes. Hypothesis (yours to validate or refute): the mispaired core placement breaks the PI race window geometry on this kernel/SoC topology.

## What to investigate (source-first)
1. kernel::pin_to_core() implementation — does it check return values? Does it use sched_setaffinity or pthread_setaffinity_np? Silent failure mode?
2. Diff ad5521a7 vs 7f07ca57 for anything that could affect scheduling/affinity indirectly:
   - src/core/support/util.cpp (disable_rseq_for_thread?)
   - src/core/session/backend/cve_2026_43499_backend.cpp (new 272-line backend — thread creation order, nice values, cpuset mutation, prctl calls)
   - src/core/memory/address_space.cpp, payload_builder.cpp
3. runtime_config.cpp: is consumer_cpu parsed from profile correctly in the patched build? Could profile parse change cause consumer_cpu to read as 5? Add diagnostics if so.
4. Thread creation order: does any new code set process-wide affinity/cpuset or nice BEFORE consumer_thread pins itself, causing the pin to be overridden or to fail?
5. rseq disabling per-thread: could it interact with sched_getcpu reporting?

## Deliverables
1. A written diagnosis (in the commit message or a DIAGNOSIS.md at repo root) explaining the most likely mechanism, citing file:line.
2. Minimal source fix implementing your diagnosis. If the mechanism cannot be determined from source alone, implement defensive improvements anyway: e.g. verify pin succeeded (check sched_getaffinity after pin), log the actual allowed cpuset mask at startup, retry pin once, and make consumer_cpu overridable via env var GL_CONSUMER_CPU for field testing. Prefer small, reviewable diffs.
3. Commit on branch fix/consumer-pinning with a clear message. Push to origin. Do NOT trigger CI, do NOT open a PR, do NOT merge anything.
4. Build check: if a Gradle/native build command is available in-repo and quick (<5 min), verify compilation; otherwise note that CI will validate.

## Hard constraints
- Do not modify files outside this repo.
- Do not exfiltrate or print secrets/tokens.
- Keep the diff focused; no refactors unrelated to the pinning issue.
- Report back: branch name, commit sha, push result, diagnosis summary, and the exact diffstat.