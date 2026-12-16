# Project instructions

- Read the affected code and tests. Keep the [English](README.md) and [Chinese](README.zh-CN.md) READMEs in sync. Use the commands in the README.
- Before optimizing, search the [method catalog](benchmarks/README.md) by operation and mechanism with `pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "<terms>"`. For a repeat, state what changed and what would alter the decision. Record the method, evidence, outcome and retry condition even when discarding the implementation. Keep prior decisions intact.
- If `AGENTS.local.md` exists, follow its additional local safety and verification instructions. Never commit it, private notes, clipboard content, user identifiers, store locations, database files, or their sidecars.
- Default functional and performance checks require an existing active store and must open it read-only. Do not create, migrate, compact, copy, or export a real store for testing. Never fall back to fixtures or count isolated tests as live coverage. Use disposable data for write tests.
- Run only the relevant checks. On Windows, use `scripts/run-check.ps1` for agent-driven checks and verify the worker result, not just the process launch. Get separate authorization for real-data operations, paid calls, pushes, tags, releases, or deployment.
- Check `git status --short`, stage explicit paths, review `git diff --cached`, and run `git diff --cached --check`. Keep unrelated changes out. Use `type(scope): summary`; the summary and body may be Chinese, English, or both.
- On a fresh clone with no other hooks, run `git config --local core.hooksPath .githooks`. If hooks are already configured, invoke `.githooks/check_commit_message.py` from the existing `commit-msg` hook with the message file and propagate its exit status.
