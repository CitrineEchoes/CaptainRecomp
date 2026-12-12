"""The Windows cross build's sysroot (tools/wincross/build.sh): MSYS2 UCRT64's packages - the same the Windows CI
installs (.github/workflows/build.yml) - unpacked on Linux into build/wincross/ucrt64, for clang --target
x86_64-w64-mingw32 --sysroot. The MinGW headers and C runtime, GCC's libstdc++ / libgcc (UCRT64's clang links those),
SDL3, the Vulkan headers and loader, Vulkan Memory Allocator, shaderc, SPIRV-Tools and zstd, with what they depend on.

The package list is resolved once from MSYS2's package database and written to tools/wincross/packages.lock (name,
file, sha256): later runs fetch exactly those files and check each one's hash. `--update` resolves again (newer
packages). MSYS2's mirror keeps old package files, so a lock stays usable.

usage: python3 tools/wincross/sysroot.py [--update]
"""
import io
import os
import re
import subprocess
import sys
import tarfile
import urllib.request
import hashlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
REPO = 'https://repo.msys2.org/mingw/ucrt64/'
PREFIX = 'mingw-w64-ucrt-x86_64-'
WANT = ['crt', 'headers', 'winpthreads', 'gcc', 'gcc-libs', 'sdl3', 'vulkan-headers', 'vulkan-loader',
        'vulkan-memory-allocator', 'shaderc', 'spirv-tools', 'spirv-headers', 'zstd',
        'llvm-libs', 'libiconv']  # (the last two: their licences, which tools/dist_licenses.sh ships as on the CI)
# what those depend on that a build never uses (programs, interpreters): left out
SKIP = {'python', 'perl', 'binutils', 'gdb', 'tcl', 'tk', 'ncurses', 'readline', 'sqlite3', 'libsystre', 'libtre',
        'mpdecimal', 'tzdata', 'openssl', 'ca-certificates', 'p11-kit', 'libtasn1', 'libffi', 'expat', 'xz', 'bzip2',
        'termcap', 'mpc', 'mpfr', 'gmp', 'isl', 'windows-default-manifest', 'gettext-runtime', 'libxml2',
        'zlib', 'cc-libs', 'libtre-git', 'libsystre'}
LOCK = os.path.join(ROOT, 'tools', 'wincross', 'packages.lock')
OUT = os.path.join(ROOT, 'build', 'wincross')
DL = os.path.join(OUT, 'pkgs')


def get(url):
    with urllib.request.urlopen(url, timeout=120) as r:
        return r.read()


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def resolve():
    """name -> (file, sha256) for WANT and their dependencies, from the current package database"""
    db = get(REPO + 'ucrt64.db')
    pkgs, provides = {}, {}
    with tarfile.open(fileobj=io.BytesIO(db)) as t:  # (the database is a gzip / zstd tar: gzip here)
        for m in t.getmembers():
            if not m.name.endswith('/desc'):
                continue
            text = t.extractfile(m).read().decode()
            fields, key = {}, None
            for line in text.splitlines():
                if line.startswith('%') and line.endswith('%'):
                    key = line[1:-1]; fields[key] = []
                elif line and key:
                    fields[key].append(line)
            name = fields['NAME'][0]
            pkgs[name] = fields
            for p in fields.get('PROVIDES', []):
                provides[re.split('[<>=]', p)[0]] = name
    out, todo = {}, [PREFIX + w for w in WANT]
    while todo:
        n = re.split('[<>=]', todo.pop())[0]
        n = n if n in pkgs else provides.get(n, n)
        if n in out or n[len(PREFIX):] in SKIP:
            continue
        if n not in pkgs:
            sys.exit('sysroot.py: no package %s' % n)
        f = pkgs[n]
        out[n] = (f['FILENAME'][0], f['SHA256SUM'][0])
        todo += f.get('DEPENDS', [])
    return out


def main():
    os.makedirs(DL, exist_ok=True)
    if '--update' in sys.argv or not os.path.exists(LOCK):
        lock = resolve()
        with open(LOCK, 'w', newline='\n') as f:
            f.write('# tools/wincross/sysroot.py: MSYS2 UCRT64 packages of the Windows cross build (name file sha256)\n')
            for n in sorted(lock):
                f.write('%s %s %s\n' % (n, lock[n][0], lock[n][1]))
    lock = {}
    for line in open(LOCK):
        if line.strip() and not line.startswith('#'):
            n, fn, sh = line.split()
            lock[n] = (fn, sh)
    stamp = os.path.join(OUT, 'ucrt64', '.lock')
    want_stamp = sha256(LOCK)
    if os.path.exists(stamp) and open(stamp).read() == want_stamp:
        print('build/wincross/ucrt64: up to date (%d packages)' % len(lock))
        return
    subprocess.run(['rm', '-rf', os.path.join(OUT, 'ucrt64')], check=True)
    os.makedirs(os.path.join(OUT, 'unpack'), exist_ok=True)
    for n, (fn, sh) in sorted(lock.items()):
        p = os.path.join(DL, fn)
        if not os.path.exists(p) or sha256(p) != sh:
            print('fetch', fn)
            data = get(REPO + fn)
            if hashlib.sha256(data).hexdigest() != sh:
                sys.exit('sysroot.py: %s: sha256 differs from the lock' % fn)
            with open(p + '.part', 'wb') as f:
                f.write(data)
            os.replace(p + '.part', p)
        # (only ucrt64/: the package's metadata files stay out; a package with no files there - gcc-libs, a
        # meta package - unpacks nothing)
        subprocess.run(['tar', '--zstd', '-xf', p, '-C', os.path.join(OUT, 'unpack'), '--wildcards', 'ucrt64/*'],
                       check=False, stderr=subprocess.DEVNULL)
    os.replace(os.path.join(OUT, 'unpack', 'ucrt64'), os.path.join(OUT, 'ucrt64'))
    os.rmdir(os.path.join(OUT, 'unpack'))
    with open(stamp, 'w') as f:
        f.write(want_stamp)
    print('build/wincross/ucrt64: %d packages' % len(lock))


main()
