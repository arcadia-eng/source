import os
from pathlib import Path
import subprocess
import sys
import tempfile


SRC = str(Path(sys.argv[1]).resolve())
REVIEW = ["log", "-101", "-z", "--format=%H%x00%s%x00%an%x00%at", "--max-age=0", "--min-age=4102444800"]
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
ENV.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
           GIT_AUTHOR_NAME="Ada Example", GIT_AUTHOR_EMAIL="a@example.org",
           GIT_COMMITTER_NAME="Lee", GIT_COMMITTER_EMAIL="l@example.org")


def run(*args, data=b"", **env):
    p = subprocess.run(args, input=data, capture_output=True, env=ENV | env)
    return p.returncode, p.stdout, p.stderr


def git(*args, **kwargs):
    code, out, err = run("git", *args, **kwargs)
    assert not code, (args, err)
    return out


def native(*args, **env):
    want, got = run("git", *args, **env), run(SRC, *args, PATH="", **env)
    assert want == got, (args, want, got)


def fallback(*args):
    want = run("git", *args)
    assert run(SRC, *args, PATH="")[0] == 127, (args, "answered without Git")
    got = run(SRC, *args)
    assert want == got, (args, want, got)


def review(upstream, **env):
    fields = git(*REVIEW, "HEAD", "--").split(b"\0")[:-1]
    pushed = git("rev-list", upstream).split()
    want = []
    for i in range(0, len(fields), 4):
        want += [*fields[i:i + 4], b"%d" % (fields[i] in pushed)]
    got = run(SRC, *REVIEW, "--upstream=" + upstream, "HEAD", "--", PATH="", **env)
    assert got == (0, b"\0".join([*want, b""]), b""), got


def ref_queries(alg, env):
    remote = "refs/remotes/origin/main"
    alias = "refs/remotes/origin/HEAD"
    fallback("symbolic-ref", alias, remote)
    git("symbolic-ref", "refs/custom/alias", alias)
    for name in ("HEAD", alias, "refs/custom/alias", remote, "refs/heads/absent"):
        native("symbolic-ref", name, **env)
        native("symbolic-ref", "-q", "--short", name, **env)
    native("-C", "linked", "symbolic-ref", "HEAD", **env)
    native("-C", "linked", "symbolic-ref", "--quiet", "HEAD", **env)
    native("-C", "linked", "symbolic-ref", "--short", alias, **env)
    native("show-ref", "--verify", "--", "HEAD", remote, alias, **env)
    native("show-ref", "--verify", remote, "refs/heads/absent", **env)
    native("show-ref", "--verify", "-q", "refs/heads/absent", **env)
    native("show-ref", "--verify", "--quiet", remote, **env)
    broken = Path(".git/refs/heads/dangling")
    broken.write_text("a" * len(git("rev-parse", "HEAD").strip()) + "\n")
    native("show-ref", "--verify", "-q", "refs/heads/dangling", **env)
    broken.unlink()
    for name in (remote, "foo/bar", "foo./bar", "refs/heads/@", "refs/heads/-x", "HEAD", "@", "/x",
                 "a//b", "a/b/", "a/.b", "a/b.", "a/b..c", "a/b@{c", "a/b.lock/c", "a/b.lock"):
        native("check-ref-format", name, **env)
    for ch in "\x01\x7f ~^:?*[\\":
        native("check-ref-format", "a/b" + ch, **env)
    native("check-ref-format", "--", remote, **env)
    native("rev-parse", "--short", "HEAD", **env)
    native("rev-parse", "--short=10", "--verify", "-q", "--end-of-options", "HEAD~1", **env)
    native("rev-parse", "--verify", "--short", "--quiet", "missing", **env)
    git("config", "core.abbrev", "12")
    native("rev-parse", "--short", remote, **env)
    native("log", "--format=%h %H", "HEAD", **env)
    native("log", "--oneline", "HEAD", **env)
    git("config", "--unset", "core.abbrev")
    pair = (b"142", b"784") if alg == "sha1" else (b"126", b"337")
    for i, data in enumerate(pair):
        oid = git("hash-object", "-w", "--stdin", data=data).strip().decode()
        git("tag", f"prefix-{i}", oid)
    assert len(git("rev-parse", "--short=4", oid).strip()) == 5
    native("rev-parse", "--short=2", oid, **env)
    return oid


def sandbox():
    pairs = [("core.hooksPath", "/dev/null"), ("core.fsmonitor", "false"),
             ("maintenance.auto", "false"), ("gc.auto", "0"),
             ("core.quotepath", "false"), ("core.lockfilePid", "true")]
    env = {"GIT_CONFIG_COUNT": str(len(pairs))}
    for i, (key, value) in enumerate(pairs):
        env[f"GIT_CONFIG_KEY_{i}"] = key
        env[f"GIT_CONFIG_VALUE_{i}"] = value
    count = ("rev-list", "--count", "HEAD")
    review("refs/heads/x", **env)
    native(*count, **env)
    native("merge-base", "--is-ancestor", "--", "x", "HEAD", **env)
    native("rev-parse", "--verify", "--end-of-options", "origin/main^{commit}", **env)
    native("rev-parse", "--show-toplevel", **env)
    params = " ".join(f"'{key}'='{value}'" for key, value in pairs)
    native(*count, GIT_CONFIG_PARAMETERS=params)
    native(*count, GIT_CONFIG_PARAMETERS="'CORE.HOOKSPATH=/dev/null'", **env)
    for bad in (dict(GIT_CONFIG_VALUE_0="/tmp/evil"), dict(GIT_CONFIG_VALUE_1="/tmp/evil"),
                dict(GIT_CONFIG_VALUE_1="true"), dict(GIT_CONFIG_KEY_5="foo.bar", GIT_CONFIG_VALUE_5="1"),
                dict(GIT_CONFIG_COUNT="7", GIT_CONFIG_KEY_6="gc.auto"), dict(GIT_CONFIG_COUNT="6x"),
                dict(GIT_CONFIG_PARAMETERS="'core.hooksPath'='/dev/null=evil'")):
        assert run(SRC, *count, PATH="", **(env | bad))[0] == 127, bad
    return env


def commit(name, when, *parents):
    args = [arg for p in parents for arg in ("-p", p)]
    oid = git("commit-tree", TREE, *args,
              data=(name + "  \n second line café\n\nbody\n" * 200).encode(),
              GIT_AUTHOR_DATE=f"@{1600000000 + when} +0100",
              GIT_COMMITTER_DATE=f"@{1700000000 + when} -0300").strip().decode()
    git("update-ref", "refs/heads/" + name, oid)
    return Path(".git/objects") / oid[:2] / oid[2:]


def locations(*directory):
    for flag in ("--show-prefix", "--show-cdup", "--is-inside-git-dir", "--absolute-git-dir"):
        native(*directory, "rev-parse", flag)


def queries(*directory):
    locations(*directory)
    native(*directory, "rev-parse", "--git-dir", "--git-common-dir", "--is-inside-work-tree", "--is-bare-repository")
    for flag in ("--show-toplevel", "--abbrev-ref HEAD", "--symbolic-full-name HEAD", "--verify HEAD"):
        native(*directory, "rev-parse", *flag.split())


def revisions():
    head = git("rev-parse", "HEAD").strip().decode()
    for rev in ("HEAD", "main", "refs/heads/main", "origin/main", "release", "release^{}",
                "refs/tags/release^{tree}", "release^{commit}", head, head[:9], head[:12].upper(),
                TREE + "^{tree}", "absent"):
        native("rev-parse", "--verify", "--end-of-options", rev)
    native("rev-parse", "--verify", "--quiet", "absent")
    assert run(SRC, "rev-parse", "--verify", "-q", TREE + "^{commit}", PATH="") == (1, b"", b"")


def ranges():
    for a, b in (("topic", "HEAD"), ("HEAD", "topic"), ("HEAD", "HEAD"),
                 ("x", "y"), ("right", "x"), ("x", "island")):
        native("merge-base", "--is-ancestor", "--", a, b)
        native("merge-base", "--all", a, b)
        native("rev-list", "--reverse", f"{a}...{b}")
        native("log", "--oneline", "--no-merges", f"{a}...{b}")
        native("rev-list", "--left-right", "--count", f"{a}...{b}")
    native("rev-list", "--count", "HEAD")
    native("rev-list", "--count", "left..HEAD")
    native("rev-list", "--count", "x..y")
    native("rev-list", "--count", "x..left")
    for flags in ([], ["--left-only"], ["--right-only"], ["--left-right", "--right-only"]):
        native("rev-list", "--count", *flags, "left...HEAD")


def formats():
    native("log", "--format=%h %H %P%n%an <%ae> %at%x09%cn <%ce> %ct%x00%% %s%n%B", "HEAD")
    native("log", "--pretty=format:%h %s", "-3", "HEAD")
    native("log", "--pretty=tformat:%H%n%B", "-z", "root")
    native("log", "--pretty=oneline", "HEAD")
    native("log", "--oneline", "--author=Ada <a", "HEAD")
    native("log", "--oneline", "--author=Example <a@example", "--grep=right", "-1", "HEAD")
    native("log", "--format=%h %s", "--author=ada", "HEAD")
    native("log", "--oneline", "--grep=café", "--since=1700000004", "--until=1700000006", "x")
    native("log", "--oneline", "--after=2023-11-14T22:13:24Z", "--before=2023-11-14T22:13:26Z", "x")
    native("rev-list", "--since=2023-11-13", "--until=2023-11-15", "--grep=body", "HEAD")
    native("rev-list", "--count", "--author=Example", "--grep=left", "right..x")
    native("rev-list", "--count", "--until=1700000003", "x")


def answers():
    ranges()
    revisions()
    native("merge-base", "--", "x", "HEAD")
    native("rev-list", "--count", "--first-parent", "HEAD")
    native("rev-list", "--count", "--no-merges", "HEAD")
    native("rev-list", "--merges", "--reverse", "-n2", "HEAD")
    native("rev-list", "--left-right", "--count", "--no-merges", "x...topic")
    native("rev-list", "--count", "x...topic")
    native("log", "--first-parent", "--merges", "--reverse", "--oneline", "--max-count=2", "HEAD")
    native("rev-list", "HEAD", "--not", "right")
    native("rev-list", "--first-parent", "-3", "HEAD")
    for a, b in (("x", "y"), ("HEAD", "left"), ("HEAD", "island")):
        native("merge-base", a, b)
    native("log", "-n", "20", "--oneline")
    native("log", "-n", "20", "--format=raw")
    review("refs/heads/x")


def path_history(alg):
    git("init", "-q", "-b", "main", "--object-format=" + alg)
    Path("dir/sub").mkdir(parents=True)
    file = Path("dir/sub/file")
    other = Path("dir/other")

    def save(name, when):
        git("add", "-A")
        git("commit", "-qm", name, GIT_COMMITTER_DATE=f"@{1700000000 + when} +0000")

    file.write_text("base")
    save("root", 1)
    git("checkout", "-qb", "side")
    Path("same").touch()
    file.write_text("side")
    save("modify", 2)
    file.chmod(0o755)
    save("mode", 3)
    git("checkout", "-q", "main")
    Path("same").touch()
    other.write_text("main")
    save("add", 4)
    git("merge", "-qm", "merge", "side", GIT_COMMITTER_DATE="@1700000005 +0000")
    file.unlink()
    save("delete", 6)
    Path("unrelated").touch()
    save("skip", 7)
    for packed in (False, True):
        if packed:
            git("repack", "-ad")
            git("commit-graph", "write", "--reachable")
        for paths in ((str(file),), (str(other),), ("dir",), ("dir/sub/",), (str(file), str(other)), ("absent",)):
            for opts in ((), ("--first-parent",)):
                native("rev-list", *opts, "HEAD", "--", *paths)
                native("log", *opts, "--format=%H %s", "--", *paths)
            native("rev-list", "--count", "HEAD~3..HEAD", "--", *paths)
            native("log", "--oneline", "-n", "2", "HEAD", "--", *paths)
        native("rev-list", "HEAD", "--", "same")
        native("log", "--", "dir")
        native("log", "--first-parent", "--", str(file))
        native("rev-list", "--oneline", "HEAD", "--", str(file))
        native("rev-list", "--count", "HEAD", "--", str(file))
        native("rev-list", "-n1", "HEAD", "side", "--", "dir")
        native("-C", "dir/sub", "log", "--oneline", "--", "file", "../other")
        native("-C", "dir", "rev-list", "HEAD", "--", ".")
    git("worktree", "add", "-q", "--detach", "linked")
    native("-C", "linked/dir", "log", "--oneline", "--", "sub/file")
    git("clone", "-q", "--bare", ".", "bare")
    native("-C", "bare", "rev-list", "HEAD", "--", "dir")
    for pattern in (":(glob)dir/**", "dir/*", "d?r", "[d]ir"):
        fallback("rev-list", "HEAD", "--", pattern)
    fallback("log", "--oneline", "--follow", "--", str(file))
    Path(".mailmap").write_text("Ada <a@example.org>\n")
    fallback("log", "--", "dir")


def exercise(alg):
    global TREE
    git("init", "-q", "-b", "main", "--object-format=" + alg)
    queries()
    native("symbolic-ref", "--short", "HEAD")
    native("rev-parse", "--verify", "-q", "HEAD")
    fallback("merge-base", "--is-ancestor", "HEAD", "HEAD")
    TREE = git("mktree").strip().decode()
    commit("root", 1)
    commit("left", 4, "root")
    commit("right", 3, "root")
    commit("island", 2)
    commit("x", 6, "left", "right")
    commit("y", 7, "right", "left")
    commit("topic", 5, "root")
    commit("main", 8, "x", "y", "topic")
    git("update-ref", "refs/remotes/origin/main", "main")
    git("tag", "-a", "release", "-m", "release")
    queries()
    Path("a/b").mkdir(parents=True)
    queries("-C", "a/b")
    git("worktree", "add", "-q", "--detach", "linked")
    queries("-C", "linked")
    Path("linked/sub/dir").mkdir(parents=True)
    locations("-C", "linked/sub/dir")
    locations("-C", ".git")
    locations("-C", ".git/objects")
    locations("-C", ".git/logs")
    git("clone", "-q", "--bare", ".", "bare")
    queries("-C", "bare")
    locations("-C", "bare/objects")
    revisions()
    fallback("merge-base", "--is-ancestor", "HEAD", "missing")
    fallback("rev-list", "--left-right", "--count", "missing...HEAD")
    ranges()
    formats()
    for arg in ("--grep=le.t", "--author=^Ada", "--since=2 weeks ago", "--invert-grep",
                "--all-match", "--regexp-ignore-case", "-i"):
        fallback("log", "--oneline", arg, "HEAD")
    git("commit-graph", "write", "--reachable", "--split=no-merge")
    commit("above", 2, "main")
    commit("main", 9, "above", "right")
    fallback("rev-list", "--count", "HEAD..topic")
    env = sandbox()
    oid = ref_queries(alg, env)
    if alg == "sha1":
        answers()
        git("commit-graph", "write", "--reachable", "--split=no-merge")
        answers()
    git("commit-graph", "write", "--reachable")
    git("pack-refs", "--all")
    git("repack", "-ad")
    native("show-ref", "--verify", "refs/remotes/origin/main", "refs/tags/release", **env)
    native("rev-parse", "--short=4", oid, **env)
    git("multi-pack-index", "write")
    native("rev-parse", "--short=4", oid, **env)
    answers()
    formats()


def refuse():
    count = ("rev-list", "--count", "HEAD")
    graph = Path(".git/objects/info/commit-graph")
    data = graph.read_bytes()
    graph.chmod(0o644)
    for bad in (data[:len(data) // 2], data[:-1], data[:8] + b"\xff" * 24 + data[32:]):
        graph.write_bytes(bad)
        fallback(*count)
    graph.write_bytes(data)
    native(*count)

    for path in (".git/shallow", ".git/info/grafts"):
        Path(path).write_bytes(git("rev-parse", "x"))
        fallback(*count)
        fallback("rev-parse", "--verify", "HEAD")
        fallback("merge-base", "--is-ancestor", "root", "x")
        fallback("rev-list", "--left-right", "--count", "x...y")
        Path(path).unlink()

    commit("deep", 4, "topic")
    commit("m1", 9, "left", "deep")
    commit("m2", 9, "deep", "left")
    fallback("merge-base", "m1", "m2")
    native("merge-base", "--all", "m1", "m2")
    fallback("-C", ".git", "-C", "..", "log", "--graph", "--oneline")
    assert run(SRC, "-C.git", "log", "--graph") == run("git", "-C", ".git", "log", "--graph")

    broken = commit("broken", 11, "main")
    broken.chmod(0o644)
    data = broken.read_bytes()
    broken.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    fallback("log", "-1", "--oneline", "broken")
    broken.unlink()
    fallback("rev-list", "--count", "broken")

    git("update-ref", "ORIG_HEAD", "left")
    native("log", "-1", "--oneline", "ORIG_HEAD")
    git("update-ref", "refs/heads/ORIG_HEAD", "right")
    fallback("log", "-1", "--oneline", "ORIG_HEAD")
    git("update-ref", "-d", "ORIG_HEAD")
    git("update-ref", "-d", "refs/heads/ORIG_HEAD")

    git("update-ref", "refs/remotes/origin/HEAD", "left")
    native("log", "-1", "--oneline", "origin")
    git("update-ref", "refs/heads/origin", "right")
    fallback("log", "-1", "--oneline", "origin")
    git("update-ref", "-d", "refs/remotes/origin/HEAD")
    git("update-ref", "-d", "refs/heads/origin")

    cfg = Path(".git/config")
    orig_cfg = cfg.read_text()
    try:
        cfg.write_text(orig_cfg + '\n[extensions]\n\tworktreeConfig = true\n')
        worktree = Path(".git/config.worktree")
        worktree.write_text("[core]\n\tabbrev = 12\n")
        native("log", "-1", "--oneline", "HEAD")
        worktree.unlink()
        cfg.write_text(orig_cfg + '\n[core "sub"]\n\tabbrev = 12\n[alias]\n\tl = "a\\nb"\n')
        native("log", "-1", "--oneline", "HEAD")
        cfg.write_text(orig_cfg + '\n[core]\n\tabbrev = =12\n')
        fallback("log", "-1", "--oneline", "HEAD")
        cfg.write_text(orig_cfg + '\n[includeIf"gitdir:/"]\n\tpath = x\n')
        fallback("log", "-1", "--oneline", "HEAD")
        inc = Path("a#b.cfg")
        inc.write_text("[core]\n\tabbrev = 12\n")
        cfg.write_text(orig_cfg + f'\n[include]\n\tpath = "{inc.resolve()}"\n')
        native("log", "-1", "--oneline", "HEAD")
        inc.unlink()
    finally:
        cfg.write_text(orig_cfg)

    syscfg = Path("sys.cfg")
    syscfg.write_text("[log]\n\tdecorate = full\n")
    want_sys = run("git", "log", "-1", "--oneline", "HEAD", GIT_CONFIG_NOSYSTEM="0", GIT_CONFIG_SYSTEM=str(syscfg.resolve()))
    assert run(SRC, "log", "-1", "--oneline", "HEAD", PATH="", GIT_CONFIG_NOSYSTEM="0", GIT_CONFIG_SYSTEM=str(syscfg.resolve()))[0] == 127
    assert run(SRC, "log", "-1", "--oneline", "HEAD", GIT_CONFIG_NOSYSTEM="0", GIT_CONFIG_SYSTEM=str(syscfg.resolve())) == want_sys
    syscfg.unlink()

    git("replace", "x", "island")
    git("pack-refs", "--all")
    fallback("merge-base", "--is-ancestor", "left", "x")
    fallback("rev-parse", "--verify", "x^{commit}")


for algorithm in ("sha1", "sha256"):
    cwd = os.getcwd()
    with tempfile.TemporaryDirectory() as tmp:
        try:
            os.chdir(tmp)
            Path("paths").mkdir()
            os.chdir("paths")
            path_history(algorithm)
            os.chdir("..")
            exercise(algorithm)
            if algorithm == "sha1":
                refuse()
        finally:
            os.chdir(cwd)
print("history parity passed")
