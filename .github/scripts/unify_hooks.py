import subprocess, re, sys

tip = sys.argv[1]
HOOKS = 'include/trace/hooks'
pat = re.compile(r'^(DECLARE_HOOK|DECLARE_RESTRICTED_HOOK)\((\w+),', re.M)


def show(rev, path):
    r = subprocess.run(['git', 'show', f'{rev}:{path}'], capture_output=True)
    return r.stdout.decode('utf-8', 'replace') if r.returncode == 0 else None


def blocks(txt):
    out = []
    for m in pat.finditer(txt):
        i = txt.find(');', m.end())
        if i < 0:
            continue
        out.append((txt[m.start():i + 2], m.group(2)))
    return out


r = subprocess.run(['git', 'ls-tree', '-r', '--name-only', tip, '--', HOOKS],
                   capture_output=True, text=True)
paths = [p for p in r.stdout.split() if p.endswith('.h')]
for p in paths:
    theirs = show(tip, p)
    if theirs is None:
        continue
    ours = show('HEAD', p)
    have = {n for _, n in blocks(theirs)}
    extra = []
    if ours:
        for b, n in blocks(ours):
            if n not in have:
                extra.append(b)
                have.add(n)
    txt = theirs
    if extra:
        idx = txt.rfind('#endif')
        if idx < 0:
            continue
        txt = txt[:idx] + '\n'.join(extra) + '\n\n' + txt[idx:]
    if ours != txt:
        with open(p, 'w') as f:
            f.write(txt)
        print(f'  hooks {p} (+{len(extra)})')
