import os
import re
import subprocess
import sys
from pathlib import Path


C_TOKENS = re.compile(
    r'''"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|(?P<comment>//[^\n]*|/\*)|(?P<attribute>\[\s*\[)|(?P<c23kw>\b(?:alignof|alignas|noreturn|thread_local|nullptr|constexpr)\b)''',
    re.DOTALL,
)
IGNORED_DIAGNOSTIC = re.compile(r"^[ \t]*#[ \t]*pragma\s+(?:GCC|clang)\s+diagnostic\s+ignored\b", re.MULTILINE)
PRIVATE_HINT = re.compile(r"/[hHuU]|-[^>]|[€£$]|[aA](?i:gt_|kia|sia)|[cC](?i:lau|ode)|[gG](?i:pt|h|ithub_)")
PRIVATE_MARKERS = re.compile(
    r"/(?:home|Users)/" + "work|"
    + r"/(?:home|Users)/" + "arca" + "dia|"
    + r"\b" + "arca" + r"dia-(?:work|check)-[\w-]+|"
    + r"\b(?!SHA[-]256\b)[A-Z]{2,}-\d{3,}\b|"
    + r"\b(?:cla[u]de|co[d]ex|g[p]t[- ]\d+(?:\.\d+)?|ag[t]_[A-Za-z0-9]+)\b|"
    + r"\b(?:AKIA|ASIA)[A-Z0-9]{16}\b|"
    + r"\b(?:gh[pousr]_|github_pat_|sk-(?:proj-)?)\w{16,}|"
    + r"-----BEGIN [A-Z ]*PRIVATE KEY-----|"
    + r"(?:[€£]\d|\$\d(?:[\d,.]|\s*(?:USD|EUR|GBP)\b))",
    re.IGNORECASE,
)
SKIP_DIRS = {".git", "dist", "__pycache__"}
SKIP_FILES = {"bin/src", "bin/src-sync", "bin/src-net", "bin/src-edit", "bin/src-batch", "tests/test_unit"}
MD_LINK_RE = re.compile(r"(?<!!)\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
HTML_HREF_RE = re.compile(r'<a\s+[^>]*href="([^"]+)"')
HARDCODED_GIT_RE = re.compile(r'''^GIT\s*=\s*['"]/usr/bin/git['"]|PATH\s*=\s*['"]/usr/bin:|"/usr/bin:/bin"''', re.MULTILINE)


def list_files():
    if Path(".git").exists():
        tracked = subprocess.check_output(["git", "ls-files", "-z"]).split(b"\0")
        return [Path(os.fsdecode(name)) for name in filter(None, tracked)]
    found = []
    for root, dirs, files in os.walk("."):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS and not d.endswith(".dSYM"))
        for name in sorted(files):
            if name.endswith(".o") or name.endswith(".pyc"):
                continue
            rel = Path(root, name)
            if rel.as_posix() in SKIP_FILES:
                continue
            found.append(rel)
    return found


def main():
    files = list_files()
    failed = False
    repo_root = Path.cwd().resolve()
    runners = "\n".join(
        line.partition("#")[0]
        for runner in ("tests/test_gc.sh", "Makefile")
        for line in Path(runner).read_text(encoding="utf-8").splitlines()
    )
    for path in files:
        if not path.exists():
            continue
        source = path.read_text(encoding="utf-8", errors="replace")
        if path.match("tests/test_*.py"):
            if not re.search(rf"(?<![\w.-]){re.escape(path.name)}(?![\w.-])", runners):
                print(f"{path}: reference this test in tests/test_gc.sh or Makefile", file=sys.stderr)
                failed = True
            for match in HARDCODED_GIT_RE.finditer(source):
                line = source.count("\n", 0, match.start()) + 1
                print(f"{path}:{line}: probe Homebrew git before /usr/bin/git and match delegated PATH", file=sys.stderr)
                failed = True
        is_markdown = path.suffix == ".md"
        in_fence = False
        for line, value in enumerate(source.splitlines(), 1):
            if PRIVATE_HINT.search(value) and PRIVATE_MARKERS.search(value):
                print(f"{path}:{line}: potential private reference or credential", file=sys.stderr)
                failed = True
            if not is_markdown:
                continue
            if value.lstrip().startswith("```"):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            for raw in MD_LINK_RE.findall(value) + HTML_HREF_RE.findall(value):
                if raw.startswith(("http://", "https://", "mailto:", "tel:", "#")):
                    continue
                target = (path.parent / raw.partition("#")[0]).resolve()
                if not target.is_relative_to(repo_root):
                    print(f"{path}:{line}: link escapes repository: {raw}", file=sys.stderr)
                    failed = True
        is_source = path.parts[0] == "src" and path.suffix in {".c", ".h"}
        if is_source or path == Path("tests/test_unit.c"):
            spliced = re.sub(r"\\\n", "", source)
            for match in IGNORED_DIAGNOSTIC.finditer(spliced):
                line = spliced.count("\n", 0, match.start()) + 1
                print(f"{path}:{line}: compiler warning suppression", file=sys.stderr)
                failed = True
            for match in C_TOKENS.finditer(spliced):
                if not match.lastgroup:
                    continue
                line = spliced.count("\n", 0, match.start()) + 1
                issue = "C comment"
                if match.lastgroup == "attribute":
                    issue = "C23 [[...]] attribute: use _Noreturn or __attribute__((...)) for GCC 12"
                elif match.lastgroup == "c23kw":
                    issue = f"C23 keyword {match.group(0)}: use GCC 12 -std=c2x spelling (_Alignof, _Noreturn, NULL)"
                print(f"{path}:{line}: {issue}", file=sys.stderr)
                failed = True
    if not failed:
        print(f"Hygiene check passed for {len(files)} tracked files")
    return failed


if __name__ == "__main__":
    sys.exit(main())
