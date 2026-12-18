GhostLock pass6.5 — walk-safe fake rt_mutex header plant
Branch: fix/pi-layout-5.10.236 @ 963513df
CI run: 50212433319 (Build APK gate PASSED; macOS extractor job = runner-capacity infra failure, irrelevant to the app)

Changes vs pass6.4:
- Fake rt_mutex header now populated at page base: wait_lock=0, rb_root/rb_leftmost -> planted node, owner handling per chain-walk [9] exit
- Planted waiter tree_entry encodes single-node black root (__rb_parent_color=1, derived from android12-5.10 lib/rbtree.c semantics)
- Post-plant integrity re-read: mismatch => PLANT_RECYCLED safe abort instead of triggering into freed memory
- All pass6.4 instrumentation retained (guard predicate, spray audit, PROC_EXIT, fd shield, SYSPOST)

Expected trial outcomes:
1. Route completes (escalation) - fix worked end to end
2. Safe abort logged (PLANT_RECYCLED / guard diag) - memory recycling confirmed, next step identified
3. Kernel panic again - oops family tells us which invariant still mismatches; pull bugreport
