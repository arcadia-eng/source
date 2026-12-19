# Worktree hooks

Install the [create](worktree-create.sh) and [remove](worktree-remove.sh) hooks with `jq`, Git and Source on `PATH`. Use one handler per event in [your settings](settings.example.json). Exclude `.source-worktrees/` from Git.

`WorktreeCreate` runs `src add` with detached HEAD. Save commits on a branch before removal. Use `WorktreeRemove`, `src remove` or `git worktree remove`. Never delete the checkout by hand.
