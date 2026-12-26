# Open Reflex editing turn

Owner = FREE
Token = -
SinceUTC = -
Task = -
Last release = Antigravity at 2026-12-26T16:30:21Z

Both agents use the **same local checkout**. This file controls who may write.
Only `agent-turn.ps1` should change the fields above. A free turn goes to the
first successful claimant. There is no timeout or automatic takeover.

1. From the repository root run `powershell -NoProfile -File .\agent-turn.ps1 claim Antigravity "R3 inspect camera latch"`. Substitute your own agent name and task. Save the returned token for this session only.
2. Only a successful claim permits edits, builds, test runs, Git changes or updates to shared notes. On a busy, unreadable or malformed status, stop. Never reuse a token found in this file. If an agent crashes, ask the user to confirm it stopped before recovering ownership.
3. Read [ROADMAP.md](ROADMAP.md), then the newest entry in [CHECKPOINT.md](CHECKPOINT.md). Inspect `git status --short`, `git diff`, staged and untracked files. Preserve existing work, including local files outside Git. Recheck ownership after interruptions.
4. Before handing off, finish or stop your jobs. Update the roadmap and prepend a checkpoint entry. Include any unverified changes. Run `git diff --check`.
5. Release **last** with `powershell -NoProfile -File .\agent-turn.ps1 release Antigravity "TOKEN_FROM_CLAIM"`. Verify FREE and stop writing. Codex uses the same commands with `Codex`.

The token prevents accidental release by a stale session. This is cooperative coordination. Editors that ignore this protocol can still change files. The scheduled Codex run must defer while Antigravity owns the turn.
