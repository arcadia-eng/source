import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SRC = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else Path(__file__).resolve().parents[1] / "bin/src"
SWITCH = ("switch", "--quiet", "--no-guess", "--no-recurse-submodules", "--")
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_AUTHOR_NAME="Test", GIT_AUTHOR_EMAIL="test@example.org",
           GIT_COMMITTER_NAME="Test", GIT_COMMITTER_EMAIL="test@example.org")


def config(*pairs):
    env = {"GIT_CONFIG_COUNT": str(len(pairs))}
    for i, pair in enumerate(pairs):
        env[f"GIT_CONFIG_KEY_{i}"], env[f"GIT_CONFIG_VALUE_{i}"] = pair.split("=", 1)
    return env


SANDBOX = config("core.hooksPath=/dev/null", "core.fsmonitor=false", "maintenance.auto=false",
                 "gc.auto=0", "core.quotepath=false", "core.lockfilePid=true")


class Switch(unittest.TestCase):
    def command(self, *args, **env):
        return subprocess.run(args, cwd=self.repo, env=ENV | env, capture_output=True)

    def git(self, *args):
        result = self.command("git", *args)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout.strip()

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=SRC.parents[1])
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)
        self.file = self.repo / "file"
        self.git("init", "-qb", "main")
        self.file.write_text("old")
        self.git("add", "file")
        self.git("commit", "-qm", "old")
        self.git("branch", "old")
        self.file.write_text("main")
        self.git("commit", "-qam", "main")

    def native(self, branch, **env):
        result = self.command(SRC, *SWITCH, branch, PATH="", **env)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b"", b""))
        self.assertEqual(self.git("branch", "--show-current"), branch.encode())
        self.assertEqual(self.file.read_text(), branch)

    def test_hooks(self):
        self.native("old")
        hook = self.repo / ".git/hooks/post-checkout"
        hook.parent.mkdir(exist_ok=True)
        hook.write_text("#!/bin/sh\necho ran > hook-ran\n")
        hook.chmod(0o755)
        marker = self.repo / "hook-ran"
        self.native("main", **SANDBOX)
        self.native("old", **config("core.hooksPath=/dev/null"))
        self.git("config", "core.hooksPath", "/dev/null")
        self.native("main")
        self.assertFalse(marker.exists())
        self.git("config", "--unset", "core.hooksPath")
        self.assertEqual(self.command(SRC, *SWITCH, "old").returncode, 0)
        self.assertEqual(marker.read_text(), "ran\n")

    def test_unsafe_config(self):
        for env in (config("core.hooksPath=/tmp/custom"), config("core.fsmonitor=true"),
                    config("gc.auto=0", "core.autocrlf=true"), config("other.key=false"),
                    SANDBOX | {"GIT_CONFIG_VALUE_5": "false"}, config("core.quotepath=off"),
                    {"GIT_CONFIG_COUNT": "1"}, {"GIT_CONFIG_COUNT": ""}):
            with self.subTest(env=env):
                self.assertEqual(self.command(SRC, *SWITCH, "old", PATH="", **env).returncode, 127)
                self.assertEqual(self.git("branch", "--show-current"), b"main")
                self.assertEqual(self.file.read_text(), "main")

    def test_positional(self):
        for args in ((*SWITCH, "-branch"), (*SWITCH, "--json"), (*SWITCH, "bad..ref"),
                     ("switch", "-C", "--no-guess", "old")):
            before = self.git("rev-parse", "old")
            want = self.command("git", *args)
            got = self.command(SRC, *args)
            self.assertEqual(self.git("rev-parse", "old"), before)
            self.assertNotEqual(want.returncode, 0)
            self.assertEqual((got.returncode, got.stderr), (want.returncode, want.stderr))
            self.assertEqual(self.git("branch", "--show-current"), b"main")

    def test_gitlink(self):
        for ref in ("old", "main"):
            oid = self.git("rev-parse", ref).decode()
            self.git("update-index", "--add", "--cacheinfo", f"160000,{oid},sub")
            self.git("commit", "-qm", ref)
            self.git("branch", "link-" + ref)
        self.git("commit", "-q", "--allow-empty", "-m", "same link")
        self.git("branch", "alias")
        for branch in ("alias", "link-main", "link-old", "old"):
            self.assertEqual(self.command(SRC, *SWITCH, branch, PATH="", **SANDBOX).returncode, 127)
            self.assertEqual(self.git("branch", "--show-current"), b"main")


if __name__ == "__main__":
    argv = [sys.argv[0]] + ([a for a in sys.argv[2:]] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else sys.argv[1:])
    unittest.main(argv=argv)
