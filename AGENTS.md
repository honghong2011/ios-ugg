# Working on ios-ugg (fork of ios-sweet)

## CURRENT STATE (2026-11-30)

**The iOS desktop boots on the phone (first success 2026-11-29, image from CI run
46246151318, shim-boot-0107-notouch.img). The only remaining goal is touch.**

- Touch is **not broken, it is not enabled**: `UGG INPUT: disabled (ugginput=0)`.
  `SweetHIDTouch` registers and backboardd opens it successfully. The fix is
  `enabled = 1` in `xnu-src/bsd/dev/ugg_input.c` (or boot-arg `ugginput=1`),
  **keeping it started after the root mount** — starting it earlier hangs the core
  on unbounded SPMI reads and looks exactly like a mount failure.
- Do **not** re-investigate the image, the read path or the eMMC: all three are
  excluded by measurement. errno 5 came from an **old host fastboot** that silently
  skipped the sparse blocks above 4 GiB; platform-tools 37.0.3+ fixes it.
- The catalogue extents **change with every build**. Never hard-code them; use
  `tools/read-card-header.py` and `tools/check-nodes.py --image`.

- **Start here: `E:\ios-ugg\HANDOFF.md`** - the workspace-level handoff: the goal,
  every directory in `E:\ios-ugg`, current state, operating commands and the known
  traps. Then read `NOTES-UGG.md` in this repo (our log; its top section is the
  active handoff). `NOTES.md` is the *upstream sweet* log - good for methodology,
  not for ugg's state.
- **Write your own handoff doc** as `E:\ios-ugg\HANDOFF-<date>.md`: everything you
  did (commits, CI run IDs, exact boot results, what you changed and why, what is
  unfinished, facts vs guesses). Keep the active handoff at the top of
  `NOTES-UGG.md` current too. The user hands this project between agents often.
- The user switches agents frequently. Update the active handoff in `NOTES.md`
  after each milestone and before stopping. Record commits, CI run IDs, exact
  build/boot results and unfinished work. Distinguish observations from guesses.
- Commit completed changes. Use `gh` for GitHub Actions kernel builds and logs.
  Local single-file cross-compiles are useful before spending a CI run.
- Device bring-up uses temporary `fastboot boot` images.
  **`userdata` now holds the iOS root and is written on purpose** — the user
  decided this themselves and flashes it with `fastboot flash userdata`
  (first successful desktop 2026-11-29). That supersedes the older
  "read-only, never touch" rule in this file, which was written before the
  storage bring-up existed.
  Still: **keep bootloaders, recovery, modem, persist and the partition backups
  intact**, and confirm every destructive step with the user before running it.
  Never flash anything other than `userdata` without asking.
- Keep device dumps, serial numbers and downloaded Apple artifacts out of git.

## Commit identity (do not override it)

Commits must carry the repository owner's identity, which is already set in the
user's global gitconfig:

```
user.name  = honghong2011
user.email = 1770945672@qq.com
```

**Never pass `-c user.name=... -c user.email=...` on the command line.** That is
how 127 commits ended up attributed to `lead <lead@local>`, an identity the user
does not recognise on GitHub. Just run `git commit`; the config is already right.

If a commit somehow has the wrong identity, do not rewrite published history to
fix it -- say so and let the user decide.
