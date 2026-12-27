# Arcadia Source agent instructions

Read `~/projects/arcadia/CULTURE.md` (in `arcadia-eng/arcadia`) first and follow it whenever these instructions are silent.

Arcadia Source creates copy-on-write Git worktrees on macOS APFS and Linux XFS or Btrfs. It delegates checkout to `git worktree add` on unsupported filesystems. It does not support Windows.

Run `make` to build the C23 executables `bin/src` and `bin/src-sync`. Use `src` for standalone commands or `arcadia source` through the Arcadia CLI.

## Guardrails

- NEVER introduce backwards compatibility, legacy layers, legacy shims, or legacy compatibility tests unless specifically authorized by the user. Otherwise it is considered bloat and model misalignment and MUST be deleted. This applies to every repository and every application, critical or not, with no exceptions.
- Keep each change focused on one behavior, bug fix, or optimization.
- Work on an isolated branch. Submit changes through the project review process. Never push directly to `main` or force-push.
- Create a branch for detached commits before removal. Use `src remove` or `git worktree remove`. Never delete a worktree directory by hand.
- On macOS APFS, do not run `src dedupe --apply` while editors hold open writes to those worktrees.
- Review `.sourceinclude` and `.worktreeinclude` in unfamiliar repositories before you run `src add` or `src include`. Git skips these files when Source delegates checkout to Git.
- Use only one handler per `WorktreeCreate` or `WorktreeRemove` event. If you use `contrib/worktree-hooks/`, add `.source-worktrees/` to `.gitignore` or the Git exclude file.

## Verification and benchmarks

- Run parity checks on both a reflink-capable volume (APFS, XFS with `reflink=1`, or Btrfs) and a fallback volume (e.g. ext4).
- Keep `contrib/git-wrapper` and any other Git wrappers off `PATH` when testing or measuring Git baselines.
- Benchmark only on a quiet, dedicated APFS, XFS or Btrfs volume. Keep other volumes in the same APFS container quiet. Never use ext4 results as reflink evidence.

## Arcadia skills

Load matching skills from `~/projects/skills` before work: `arcadia-anti-bureaucracy`, `arcadia-do-it-now`, `arcadia-e2e`, `arcadia-fan-out`, `arcadia-harden`, `arcadia-hill-climb`, `arcadia-landing`, `arcadia-lean-out`, `arcadia-no-comments`, `arcadia-orchestrator`, `arcadia-prove-it`, `arcadia-root-causes`, `arcadia-team-chat`, `arcadia-tests`, `arcadia-writing`.
