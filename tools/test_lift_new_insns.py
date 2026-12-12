"""Every instruction tools/lifter.py lifts since the SMOO-Plus module (hand-encoded words, no game files).

Each case is one word: the C the lifter must emit for it (checked exactly), then - compiled against runtime/cpu.h
and run - the registers and memory it must produce, so the emitted code is executed, not only matched.

Usage: test_lift_new_insns.py [-v]
"""
import os
import subprocess
import sys
import tempfile

from lifter import Lifter, Unsupported

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PC = 0x7000000000


def case(word, name, code, setup, checks):
    return (word, name, code, setup, checks)


A = 'c->x[1] = a; '

CASES = [
    # ---- RCpc (ARMv8.3) loads and stores, and the plain acquire/release pair
    case(0xC8DFFC20, 'ldar x0, [x1]', 'c->x[0] = (uint64_t)(lda64(c->x[1]));',
         A + 'm[0] = 42;', ['c->x[0] == 42']),
    case(0x08DFFC20, 'ldarb w0, [x1]', 'c->x[0] = (uint64_t)(lda8(c->x[1]));',
         A + 'm[0] = 0xabcd;', ['c->x[0] == 0xcd']),
    case(0x48DFFC20, 'ldarh w0, [x1]', 'c->x[0] = (uint64_t)(lda16(c->x[1]));',
         A + 'm[0] = 0xabcd;', ['c->x[0] == 0xabcd']),
    case(0xC89FFF5F, 'stlr xzr, [x26]', 'stl64(c->x[26], 0ull);', 'c->x[26] = a; m[0] = 1;', ['m[0] == 0']),
    # STLLR/LDLAR: the committed lifter's STLR/LDAR text, kept identical (stl/lda are release/acquire already)
    case(0xC89F7C20, 'stllr x0, [x1]', 'stl64(c->x[1], c->x[0]);', A + 'c->x[0] = 77;', ['m[0] == 77']),
    case(0xC8DF7C20, 'ldlar x0, [x1]', 'c->x[0] = (uint64_t)(lda64(c->x[1]));', A + 'm[0] = 9;', ['c->x[0] == 9']),
    case(0x48DF7C20, 'ldlarh w0, [x1]', 'c->x[0] = (uint64_t)(lda16(c->x[1]));',
         A + 'm[0] = 0x1234;', ['c->x[0] == 0x1234']),
    # ---- the exclusive pair: LDAXR/STLXR lift as LDXR/STXR, as the committed lifter did (cpu.h's helpers are
    # acquire/release atomics, the ordering is implicit); the C must stay byte-identical for the game's modules
    case(0xC85F7C00, 'ldxr x0, [x0]', 'c->x[0] = (uint64_t)(ldx64(c, c->x[0]));',
         'c->x[0] = a; m[0] = 5;', ['c->x[0] == 5', 'c->excl_addr == a', 'c->excl_val == 5']),
    case(0xC85FFF00, 'ldaxr x0, [x24]', 'c->x[0] = (uint64_t)(ldx64(c, c->x[24]));',
         'c->x[24] = a; m[0] = 6;', ['c->x[0] == 6', 'c->excl_addr == a']),
    case(0xC81EBC41, 'stlxr w30, x1, [x2]',
         '{ uint32_t st = stx64(c, c->x[2], c->x[1]); c->x[30] = (uint32_t)(st); }',
         'c->x[2] = a; c->x[1] = 12; c->excl_addr = a; c->excl_val = m[0];', ['m[0] == 12', 'c->x[30] == 0']),
    # ---- CAS, CASP (A = bit 21, L = bit 15 for CAS; bit 22 A / bit 15 L for CASP)
    case(0xC8A17DAC, 'cas x1, x12, [x13]',
         '{ c->x[12] = atomic_r_cas64(c->x[13], c->x[1], c->x[12]); } c->excl_addr = ~0ull;',
         'c->x[13] = a; m[0] = 1; c->x[1] = 1; c->x[12] = 100;', ['m[0] == 100', 'c->x[12] == 100']),
    case(0xC8E17DAC, 'casa x1, x12, [x13]',
         '{ c->x[12] = atomic_a_cas64(c->x[13], c->x[1], c->x[12]); } c->excl_addr = ~0ull;',
         'c->x[13] = a; m[0] = 1; c->x[1] = 2; c->x[12] = 100;', ['m[0] == 1', 'c->x[12] == 1']),
    case(0xC8BEFC41, 'casl x30, x1, [x2]', '{ c->x[1] = atomic_rl_cas64(c->x[2], c->x[30], c->x[1]); } ',
         'c->x[2] = a; m[0] = 3; c->x[30] = 3; c->x[1] = 4;', ['m[0] == 4', 'c->x[1] == 4']),
    case(0xC8FEFC41, 'casal x30, x1, [x2]', '{ c->x[1] = atomic_al_cas64(c->x[2], c->x[30], c->x[1]); } ',
         'c->x[2] = a; m[0] = 3; c->x[30] = 3; c->x[1] = 4;', ['m[0] == 4', 'c->x[1] == 4']),
    case(0x88A17DAC, 'cas w1, w12, [x13]',
         '{ c->x[12] = atomic_r_cas32(c->x[13], c->x[1], c->x[12]); } c->excl_addr = ~0ull;',
         'c->x[13] = a; m[0] = 0x1ffffffffull; c->x[1] = 0xffffffff; c->x[12] = 7;',
         ['(uint32_t)m[0] == 7', 'm[0] >> 32 == 1', 'c->x[12] == 7']),
    case(0xF8210040, 'ldadd x1, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_r_rmw64(c->x[2], 0, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 10; c->x[0] = 5;', ['c->x[0] == 10', 'm[0] == 15']),
    case(0xF8610040, 'ldaddl x1, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_rl_rmw64(c->x[2], 0, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 10; c->x[0] = 5;', ['c->x[0] == 10', 'm[0] == 15']),
    case(0xF8A10040, 'ldadda x1, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_a_rmw64(c->x[2], 0, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 10; c->x[0] = 5;', ['c->x[0] == 10', 'm[0] == 15']),
    case(0xF8E10040, 'ldaddal x1, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_al_rmw64(c->x[2], 0, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 10; c->x[0] = 5;', ['c->x[0] == 10', 'm[0] == 15']),
    case(0xF8208040, 'swp x0, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_r_rmw64(c->x[2], 8, c->x[0], c->x[0]); }',
         'c->x[2] = a; m[0] = 10; c->x[0] = 5;', ['c->x[0] == 10', 'm[0] == 5']),
    case(0xF8E08040, 'swpal x0, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_al_rmw64(c->x[2], 8, c->x[0], c->x[0]); }',
         'c->x[2] = a; m[0] = 10; c->x[0] = 5;', ['c->x[0] == 10', 'm[0] == 5']),
    case(0xF8211040, 'ldclr x1, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_r_rmw64(c->x[2], 1, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 0xff; c->x[0] = 0x0f;', ['c->x[0] == 0xff', 'm[0] == 0xf0']),
    case(0xF8612040, 'ldeorl x1, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_rl_rmw64(c->x[2], 2, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 0xff; c->x[0] = 0x0f;', ['c->x[0] == 0xff', 'm[0] == 0xf0']),
    case(0xF8A13040, 'ldseta x1, x0, [x2]', '{ c->x[0] = (uint64_t)atomic_a_rmw64(c->x[2], 3, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 0xf0; c->x[0] = 0x0f;', ['c->x[0] == 0xf0', 'm[0] == 0xff']),
    case(0xB8A14020, 'ldsmaxa w1, w0, [x1]', '{ c->x[0] = (uint64_t)atomic_a_rmw32(c->x[1], 4, c->x[0], c->x[1]); }',
         A + 'm[0] = 0xffffffff; c->x[0] = 5;', ['c->x[0] == 0xffffffff', 'm[0] == 5']),
    case(0xB8615020, 'ldsminl w1, w0, [x1]', '{ c->x[0] = (uint64_t)atomic_rl_rmw32(c->x[1], 5, c->x[0], c->x[1]); }',
         A + 'm[0] = 0xffffffff; c->x[0] = 5;', ['c->x[0] == 0xffffffff', 'm[0] == 0xffffffff']),
    case(0xB8E14020, 'ldsmaxal w1, w0, [x1]', '{ c->x[0] = (uint64_t)atomic_al_rmw32(c->x[1], 4, c->x[0], c->x[1]); }',
         A + 'm[0] = 3; c->x[0] = 5;', ['c->x[0] == 3', 'm[0] == 5']),
    case(0xB8210040, 'ldadd w1, w0, [x2]', '{ c->x[0] = (uint64_t)atomic_r_rmw32(c->x[2], 0, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 0xffffffff; c->x[0] = 2;', ['c->x[0] == 0xffffffff', 'm[0] == 1']),
    case(0x78210040, 'ldaddh w1, w0, [x2]', '{ c->x[0] = (uint64_t)atomic_r_rmw16(c->x[2], 0, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 0xffff; c->x[0] = 2;', ['c->x[0] == 0xffff', 'm[0] == 1']),
    case(0x38210040, 'ldaddb w1, w0, [x2]', '{ c->x[0] = (uint64_t)atomic_r_rmw8(c->x[2], 0, c->x[0], c->x[1]); }',
         'c->x[2] = a; m[0] = 0xff; c->x[0] = 2;', ['c->x[0] == 0xff', 'm[0] == 1']),
    case(0xF83F0040, 'ldadd xzr, x0, [x2]',
         '{ atomic_r_rmw64(c->x[2], 0, c->x[0], 0ull); c->excl_addr = ~0ull; }',
         'c->x[2] = a; m[0] = 10; c->x[0] = 5;', ['m[0] == 15', 'c->excl_addr == ~0ull']),

]

# Words that must stay loudly unsupported (a generation-time trap, never silently wrong): LDXP/LDAXP and
# STXP/STLXP (pair exclusives), CASB/CASH, CASP (which needs a 16-byte host atomic), and LDRA (a pointer-auth
# load sharing the LSE encoding).
UNSUPPORTED = [0xC87E3C41, 0xC83E3C41, 0x8A17DAC, 0x48A17DAC, 0xF8A30C40,
               0x082A7C40, 0x482A7C40, 0x486AFC40]  # 16-byte CASP: no host atomic in the game library


def main():
    verbose = '-v' in sys.argv
    lifter = Lifter(PC, 'c')
    fails = []

    for word, name, code, setup, checks in CASES:  # 1. the exact C
        try:
            got = lifter.lift(word, PC).code
        except Unsupported as e:
            fails.append((name, word, 'unsupported: %s' % e, code))
            continue
        if got.strip() != code.strip():
            fails.append((name, word, got, code))
    for word in UNSUPPORTED:
        try:
            lifter.lift(word, PC)
            fails.append(('%08x' % word, word, 'lifted', 'unsupported'))
        except Unsupported:
            pass

    src, n = ['#include "cpu.h"\n#include <stdio.h>\n#include <string.h>\n'], 0
    for word, name, code, setup, checks in CASES:  # 2. what the emitted C does, compiled and run
        wcond = ' && '.join(checks)
        src.append(f'static int t{n}(void) {{ static Cpu cs; Cpu *c = &cs; static _Alignas(16) uint64_t m[4]; uint64_t a = (uint64_t)m;')
        src.append(f'  memset(c, 0, sizeof *c); memset(m, 0, sizeof m); {setup} {code}')
        src.append(f'  if (!({wcond})) {{ printf("FAIL {name}: want %s\\n", "{wcond}"); return 1; }}'
                   f' printf("ok   {name}\\n"); return 0; }}')
        n += 1
    src.append('int main(void) { int bad = 0;')
    src += [f'  bad += t{i}();' for i in range(n)]
    src.append('  printf("%d/%d execute correctly\\n", ' + str(n) + ' - bad, ' + str(n) + '); return bad != 0; }')
    with tempfile.TemporaryDirectory() as tmp:
        cpath, exe = os.path.join(tmp, 't.c'), os.path.join(tmp, 't')
        with open(cpath, 'w') as f:
            f.write('\n'.join(src))
        build = subprocess.run([os.environ.get('CC', 'clang'), '-O1', '-Wall', '-Werror', '-fno-strict-aliasing',
                                '-I', os.path.join(ROOT, 'runtime'), '-o', exe, cpath, '-pthread'],
                               capture_output=True, text=True)
        if build.returncode:
            print(build.stderr[-3000:])
            fails.append(('compile', 0, build.stderr[-300:], ''))
        else:
            run = subprocess.run([exe], capture_output=True, text=True)
            print(run.stdout.strip() if verbose else run.stdout.strip().split('\n')[-1])
            if run.returncode:
                fails.append(('run', 0, run.stdout.strip()[-300:], ''))

    for f in fails:
        print(f'  {f[0]} {f[1]:08x}: got {f[2]!r} want {f[3]!r}')
    print(f'{len(CASES)} instructions: {len([f for f in fails if f[1]])} failing')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
