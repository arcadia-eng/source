import os
import subprocess
import sys
import tempfile
from pathlib import Path


SRC_BIN = Path(sys.argv[1]).resolve()
GIT = next((p for p in ("/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git") if Path(p).is_file()), "/usr/bin/git")
V2 = '--porcelain=v2'


def exercise(repo, algorithm):
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    env.update(HOME=str(repo.parent), XDG_CONFIG_HOME=str(repo.parent), GIT_CONFIG_NOSYSTEM='1',
               PATH=f'{Path(GIT).parent}:' + env['PATH'], GIT_OPTIONAL_LOCKS='0')
    trace = repo.parent / 'trace'
    native = delegated = 0

    def git(*args):
        return subprocess.run([GIT, *args], cwd=repo, env=env, check=True, capture_output=True).stdout

    def check(*args, fallback=False, version=V2):
        nonlocal native, delegated
        command = ('status', version, *args)
        expected = git(*command)
        for log in (str(trace), '1'):
            trace.write_bytes(b'')
            result = subprocess.run([SRC_BIN, *command], cwd=repo, env=dict(env, GIT_TRACE=log),
                                    capture_output=True)
            observed = result.stderr + trace.read_bytes()
            assert result.returncode == 0, (command, observed)
            assert result.stdout == expected, (algorithm, command, expected, result.stdout)
            assert (b'built-in: git status' in observed) == fallback, (algorithm, command, observed)
            assert b'runtime error:' not in observed and b'Sanitizer' not in observed, observed
        native += not fallback
        delegated += fallback

    repo.mkdir()
    git('init', '-q', '-b', 'topic/a.b', '--object-format=' + algorithm)
    git('config', 'user.email', 'test@example.org')
    git('config', 'user.name', 'Test')
    check('-b')
    for name in ('modified', 'deleted', 'both', 'staged', 'removed', 'executable', 'staged-delete', 'type'):
        (repo / name).write_text(name + '\n')
    (repo / 'link').symlink_to('modified')
    git('add', '.')
    check('--branch', '-z', version='--porcelain=2')
    git('commit', '-qm', 'base')
    check()
    check('-b')
    git('checkout', '-q', '--detach')
    check('-b')
    git('switch', '-q', 'topic/a.b')
    (repo / 'modified').write_text('unstaged')
    (repo / 'deleted').unlink()
    (repo / 'executable').chmod(0o755)
    (repo / 'link').unlink()
    (repo / 'link').symlink_to('both')
    (repo / 'type').unlink()
    (repo / 'type').symlink_to('both')
    check('-z')
    quoted = 'space "\\\t\n\a\b\v\f\r\x01\x7f雪'
    for name in ('both', 'staged', 'removed', 'added', 'new', quoted):
        (repo / name).write_text('indexed')
        git('add', name)
    (repo / 'both').write_text('twice')
    (repo / 'added').write_text('again')
    (repo / 'removed').unlink()
    (repo / 'untracked').mkdir()
    (repo / 'untracked' / quoted).touch()
    (repo / 'plain space').touch()
    (repo / '雪').touch()
    for option in ('-uno', '-unormal', '-uall', '-u'):
        check(option)
    check('-z', '--branch', '-uall')
    pairs = [('core.hooksPath', '/dev/null'), ('core.fsmonitor', 'false'), ('maintenance.auto', 'false'),
             ('gc.auto', '0'), ('core.quotepath', 'false'), ('core.lockfilePid', 'true')]
    plain = env.copy()
    env['GIT_CONFIG_COUNT'] = str(len(pairs))
    for i, (key, value) in enumerate(pairs):
        env[f'GIT_CONFIG_KEY_{i}'] = key
        env[f'GIT_CONFIG_VALUE_{i}'] = value
    review = ('-z', '--no-renames', '--untracked-files=all', '--')
    (repo / 'untracked-other').touch()
    (repo / 'untracked' / '雪').touch()
    for paths in ((), ('modified',), ('untracked',), ('untracked/雪',), ('plain space',)):
        check(*review, *paths, version='--porcelain')
    check(*review, ':(glob)*', version='--porcelain', fallback=True)
    for mode in ('no', 'normal', 'all'):
        check('-z', '--untracked-files=' + mode, version='--porcelain=v1')
    env = plain
    env.update(GIT_CONFIG_COUNT='1', GIT_CONFIG_KEY_0='core.quotepath', GIT_CONFIG_VALUE_0='false')
    check('-uall')
    del env['GIT_CONFIG_COUNT'], env['GIT_CONFIG_KEY_0'], env['GIT_CONFIG_VALUE_0']
    git('config', 'core.quotepath', 'false')
    check('-uall')
    git('rm', '-q', 'staged-delete')
    check('--no-renames', '-b')
    check('--no-renames', '-u', '-z')
    git('reset', '--hard', '-q')
    git('clean', '-qfd')
    git('rm', '-q', 'deleted')
    check()
    git('reset', '--hard', '-q')
    git('mv', 'modified', 'renamed')
    check(fallback=True)
    check('--no-renames')
    git('reset', '--hard', '-q')
    git('config', 'status.renames', 'copy' if algorithm == 'sha1' else 'copies')
    (repo / 'copy').write_bytes((repo / 'modified').read_bytes())
    (repo / 'modified').write_text('new content')
    git('add', '.')
    check('-z', fallback=True)
    check('--no-renames')
    git('reset', '--hard', '-q')
    for args in (('--ignored',), ('--show-stash',), ('--', 'modified'), ('--no-ahead-behind',)):
        check(*args, fallback=True)

    def tracking():
        check('-b')
        check('-b', '-z')

    git('branch', 'base')
    git('branch', '--set-upstream-to=base')
    tracking()
    git('remote', 'add', 'origin', '.')
    upstream = 'refs/remotes/origin/main'
    git('update-ref', upstream, 'base')
    git('branch', '--set-upstream-to=origin/main')
    tracking()
    (repo / 'modified').write_text('local')
    git('commit', '-qam', 'local')
    tracking()
    check()
    git('switch', '-q', 'base')
    (repo / 'modified').write_text('other')
    git('commit', '-qam', 'other')
    git('switch', '-q', 'topic/a.b')
    git('update-ref', upstream, 'base')
    tracking()
    remote = git('commit-tree', 'HEAD^{tree}', '-p', 'HEAD', '-m', 'remote').decode().strip()
    git('update-ref', upstream, remote)
    tracking()
    git('update-ref', '-d', upstream)
    tracking()
    git('update-ref', upstream, 'base')
    tracking()
    try:
        git('merge', 'base')
    except subprocess.CalledProcessError as error:
        assert error.returncode == 1 and git('ls-files', '-u')
    else:
        raise AssertionError('expected a merge conflict')
    check('--no-renames', fallback=True)
    git('merge', '--abort')
    oid = git('rev-parse', 'HEAD').decode().strip()
    git('update-index', '--add', '--cacheinfo', '160000,' + oid + ',module')
    check(fallback=True)
    print(f'{algorithm}: {native} native, {delegated} delegated; each checked twice')


for fmt in ('sha1', 'sha256'):
    with tempfile.TemporaryDirectory() as tmp:
        exercise(Path(tmp) / 'repo', fmt)
