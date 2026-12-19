# Git PATH wrapper

Put this directory first on `PATH` to route `git worktree add` through Source. The [script](git) passes other commands to the next Git on `PATH`.

Keep the wrapper off `PATH` for parity checks and [benchmarks](../../bench/README.md). To bypass it once, set `SOURCE_GIT_WRAPPER_ACTIVE=1`.
