import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC = str(Path(sys.argv[1]).resolve())
GIT = next((p for p in ("/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git") if Path(p).is_file()), "/usr/bin/git")
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
if sys.platform == "darwin":
    ENV.setdefault("ASAN_SYMBOLIZER_PATH", "/usr/bin/atos")
    ENV.setdefault("UBSAN_SYMBOLIZER_PATH", "/usr/bin/atos")
ENV.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_AUTHOR_NAME="Ada", GIT_COMMITTER_NAME="Ada", EMAIL="ada@example.org")


def check(home, algorithm):
    env = ENV | {"HOME": str(home)}

    def git(*args):
        subprocess.run([GIT, *args], cwd=home, env=env, check=True)

    git("init", "-qb", "main", "--object-format=" + algorithm, "origin")
    for name in ("packed", "loose"):
        (home / "origin" / name).write_text("before\n")
        git("-C", "origin", "add", name)
        git("-C", "origin", "commit", "-qm", name)
        if name == "packed":
            git("-C", "origin", "repack", "-adq")
    git("clone", "-q", "--shared", "origin", "copy")
    repo = home / "copy"
    for name in ("packed", "loose"):
        (repo / name).write_text("after\n")

    def patch(binary, path):
        p = subprocess.run([binary, "diff", "HEAD"], cwd=repo, env=env | {"PATH": path}, capture_output=True)
        return p.returncode, p.stdout, p.stderr

    config = repo / ".git/config"
    original = config.read_text()
    (home / "blocked").write_text("[diff]\nexternal = /bin/true\n")
    (home / "local").write_text("[diff]\ncolorMoved = default\nalgorithm = myers\nrenames = off\n")
    (home / "settings").write_text('[includeIf "gitdir/i:~/COPY/"]\npath = local\n')
    allowed = original + '[include]\npath = ~/settings\n[includeIf "gitdir:other/"]\npath = ~/blocked\n'
    config.write_text(allowed)
    expected = patch(GIT, ENV["PATH"])
    assert expected[0] == 0 and expected[1].count(b"+after\n") == 2
    assert patch(SRC, "") == expected, algorithm
    for setting in ('[diff]\nnoprefix = true', '[diff]\nexternal = /bin/true',
                    '[include]\npath = ../../blocked', '[includeIf "onbranch:main"]\npath = ~/local',
                    '[includeIf "gitdir/i:COPY/"]\npath = ~/blocked'):
        config.write_text(original + setting + "\n")
        assert patch(SRC, "")[0] == 127, setting
        git_path = f"{Path(GIT).parent}:/usr/bin:/bin"
        assert patch(SRC, git_path) == patch(GIT, git_path), setting
    config.write_text(allowed)
    (repo / "loose").write_text("before\n")
    git("-C", "copy", "mv", "loose", "renamed")
    assert patch(SRC, "") == patch(GIT, ENV["PATH"]), algorithm


for algo in ("sha1", "sha256"):
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory).resolve(), algo)
