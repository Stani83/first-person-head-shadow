"""Fetch the pinned dependency sources (same versions as Wingflight 0.4.5) into vendor/."""
from pathlib import Path
import json, subprocess

ROOT = Path(__file__).resolve().parents[1]


def git(*args, cwd=None):
    print('git', *args, flush=True)
    subprocess.run(['git', *map(str, args)], check=True, cwd=cwd)


def main():
    deps = json.loads((ROOT / 'dependencies.json').read_text(encoding='utf-8'))['dependencies']
    for d in deps:
        target = ROOT / d['path']
        if not (target / '.git').exists():
            target.mkdir(parents=True, exist_ok=True)
            git('init', '-q', cwd=target)
            git('remote', 'add', 'origin', d['repository'], cwd=target)
            git('fetch', '-q', '--depth', '1', 'origin', d['commit'], cwd=target)
            git('checkout', '-q', '--detach', 'FETCH_HEAD', cwd=target)
        if d.get('submodules'):
            git('submodule', 'update', '--init', '--recursive', '--depth', '1', cwd=target)


if __name__ == '__main__':
    main()
