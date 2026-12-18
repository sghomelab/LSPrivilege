# projects/ghostlock — canonical folder

GhostLock = LSPrivilege-based Android root-exploit research track (PI futex race / fake rt_mutex plant), POCO F5 kernel 5.10.236-android12-9.

## Start here
- **`HANDOVER-20261218.md`** — self-contained dossier for whoever takes over (state, identifiers, hard rules, evidence paths, pass6.6 candidate directions). Recall triggers: GhostLock, pass6.5, pass6.6, LSPrivilege, rt_mutex plant, PI walk.

## Contents
- `DIAGNOSIS11-pass66-draft.md` — trial65 verdict + pass6.6 candidate directions (draft, not dispatched).
- `PASS65-README.txt` — pass6.5 change log vs pass6.4.
- `history/` — every OpenCode task spec (`opencode-task-pass*.md`) and pass summary (`pass*-summary.md`), chronologically complete.
- `transcript/001-ghostlock-build-session.{json,md}` — verbatim + readable export of OpenCode build session `ses_d7e75b3f6ffeFdr8xjQrqdGsxR`.

## Mirrored for external agents
Branch `docs/ghostlock-handover-20261218` on `sghomelab/LSPrivilege`, folder `docs/ghostlock-handover/` (same contents; Hermes-accessible without sandbox access).

Live artifacts (logs, bugreport, APK/ZIP) remain in `artifacts/` of the Hajar workspace — paths listed in the dossier §7.