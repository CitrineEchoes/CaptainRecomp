"""Function discovery and instruction census for an NSO module."""
import struct
import sys
from collections import Counter

import capstone
from nso import Nso, R_AARCH64_RELATIVE


def uleb(img, off):
    v = sh = 0
    while True:
        b = img[off]
        off += 1
        v |= (b & 0x7F) << sh
        sh += 7
        if not b & 0x80:
            return v, off


def read_encoded(img, off, enc, pc_base, data_base=0):
    """One DW_EH_PE encoded field (DWARF 4 section 7.7.1; the eh_frame address encodings add
    pcrel/datarel with a signed value, while lengths and counts use udata/sdata with a bare 0)."""
    fmt = enc & 0x0F
    app = enc & 0x70
    if fmt == 0x0B:      # sdata4
        v, size = struct.unpack_from('<i', img, off)[0], 4
    elif fmt == 0x03:    # udata4
        v, size = struct.unpack_from('<I', img, off)[0], 4
    elif fmt == 0x0A:    # sdata2
        v, size = struct.unpack_from('<h', img, off)[0], 2
    elif fmt == 0x02:    # udata2
        v, size = struct.unpack_from('<H', img, off)[0], 2
    elif fmt == 0x0C:    # sdata8
        v, size = struct.unpack_from('<q', img, off)[0], 8
    elif fmt in (0x04, 0x00):  # udata8, absptr (8-byte addresses on the Switch)
        v, size = struct.unpack_from('<Q', img, off)[0], 8
    else:                # 0x01 uleb128, 0x09 sleb128, 0x05/0x06/0x07 unaligned data
        raise ValueError(f'unsupported encoding {enc:#x}')
    if app == 0x10:      # pcrel: relative to the field
        v += off
    elif app == 0x30:    # datarel: relative to the .eh_frame_hdr
        v += data_base
    elif app not in (0x00, 0x50):  # textrel, funcrel, aligned: never in an NSO's eh_frame
        raise ValueError(f'unsupported encoding {enc:#x}')
    return v, size


def cie_augmentation(img, off):
    """The CIE at off: (augmentation string, address encoding of FDE pointers) as the .eh_frame CIE has it
    (version, augmentation, code/data alignment, return address register, 'z' augmentation data). None if
    off is not a CIE."""
    try:
        if struct.unpack_from('<I', img, off)[0] == 0 or img[off + 4:off + 8] != b'\0\0\0\0':
            return None
        p = off + 8
        if img[p] != 1:  # DWARF 2-4; NSO modules (both toolchains) are version 1
            return None
        end = img.find(b'\0', p + 1, p + 64)
        if end < 0:
            return None
        aug = img[p + 1:end].decode('ascii', 'replace')
        p = end + 1
        for _ in range(2):  # code_alignment_factor, data_alignment_factor
            _, p = uleb(img, p)
        p += 1              # return address register (version 1: one byte)
        if not aug.startswith('z'):  # no augmentation data length, no 'R': FDE pointers are absptr
            return aug, 0
        _, p = uleb(img, p)
        return aug, img[p] if 'R' in aug else 0
    except (struct.error, ValueError, IndexError):
        return None


def eh_frame_fde_starts(n):
    """Function start addresses from walking .eh_frame's CIE/FDE chain (PT_EH_FRAME region)."""
    img, start = n.image, n.position
    end = len(img)  # (the region ends where the loader's own .eh_frame does; a terminator ends it sooner)
    if not start or start >= len(img):
        return []
    starts, p, cie_cache = [], start, {}
    while p + 4 <= end:
        length = struct.unpack_from('<I', img, p)[0]
        if length == 0:  # terminator
            break
        hlen = 4
        if length == 0xFFFFFFFF:  # 64-bit DWARF
            length = struct.unpack_from('<Q', img, p + 4)[0]
            hlen = 12
        body, nxt = p + hlen, p + hlen + length
        if nxt > end:
            break
        if nxt & 3:
            # the LLD build's .eh_frame ends with a 'zPLR' CIE whose length ends unaligned: the entries after
            # an unaligned one are not to be found by 4-byte reads, so the walk stops where it starts
            break
        # a CIE's CIE pointer is 0, an FDE's is the distance back to its CIE (several CIEs are interleaved
        # with the FDEs, so each FDE looks its own up)
        cie_off = p + hlen - struct.unpack_from('<I', img, body)[0]
        if cie_off != p and start <= cie_off < body:
            cie = cie_cache.get(cie_off)
            if cie is None:
                cie = cie_cache[cie_off] = cie_augmentation(img, cie_off)
            if cie is not None:
                try:
                    v, _ = read_encoded(img, body + 4, cie[1], cie_off)
                except (ValueError, struct.error):
                    v = None
                if v is not None:
                    starts.append(v)
        p = nxt
    return starts


def eh_frame_functions(n):
    """Function start addresses from .eh_frame_hdr's binary search table exactly as before; only when that
    table is absent or unusable, from walking .eh_frame (clang/LLD's .eh_frame_hdr can be empty or
    mispositioned, and needs no header on the walk's side). The table comes first so that a module whose
    .eh_frame also walks (the Nintendo toolchain's) keeps the function set the table alone gave it."""
    hdr = getattr(n, 'eh_start', 0)
    if hdr and hdr + 12 <= len(n.image) and n.image[hdr] == 1:
        try:
            return _eh_frame_hdr_functions(n)
        except (ValueError, struct.error, IndexError):
            pass
    return eh_frame_fde_starts(n)


def _eh_frame_hdr_functions(n):
    img, hdr = n.image, n.eh_start
    # the header version byte is not checked (as before); a datarel field is relative to the header
    _, ptr_enc, cnt_enc, tbl_enc = img[hdr:hdr + 4]
    off = hdr + 4
    _, sz = read_encoded(img, off, ptr_enc, hdr, hdr)
    off += sz
    count, sz = read_encoded(img, off, cnt_enc, hdr, hdr)
    off += sz
    starts = []
    for _ in range(count):
        loc, sz = read_encoded(img, off, tbl_enc, hdr, hdr)
        off += sz
        _, sz = read_encoded(img, off, tbl_enc, hdr, hdr)
        off += sz
        starts.append(loc)
    return starts


def discover(n):
    text_lo, text_hi = n.text[0], n.text[0] + n.text[1]
    in_text = lambda a: text_lo <= a < text_hi and a % 4 == 0
    funcs = {}
    for a in eh_frame_functions(n):
        if in_text(a):
            funcs[a] = 'eh'
    for name, info, shndx, value, size in n.syms:
        if shndx and in_text(value) and (info & 0xF) == 2:
            funcs.setdefault(value, 'sym')
    # Code pointers stored in data (vtables, callbacks)
    ptr_targets = set()
    for off, typ, sym, add in n.relocs:
        if typ == R_AARCH64_RELATIVE and in_text(add):
            ptr_targets.add(add)
    for a in ptr_targets:
        funcs.setdefault(a, 'ptr')
    # BL targets
    code = bytes(n.image[text_lo:text_hi])
    words = struct.unpack(f'<{len(code) // 4}I', code)
    for i, w in enumerate(words):
        if (w & 0xFC000000) == 0x94000000:
            imm = w & 0x03FFFFFF
            if imm & 0x02000000:
                imm -= 0x04000000
            t = text_lo + i * 4 + imm * 4
            if in_text(t):
                funcs.setdefault(t, 'bl')
    return funcs, words


def census(n, words):
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    c = Counter()
    bad = 0
    code = struct.pack(f'<{len(words)}I', *words)
    off = 0
    while off < len(code):
        got = False
        for ins in md.disasm_lite(code[off:], n.text[0] + off):
            c[ins[2]] += 1
            off += 4
            got = True
        if off < len(code):   # undecodable word: skip it
            bad += 1
            off += 4
    return c, bad


if __name__ == '__main__':
    n = Nso(sys.argv[1])
    funcs, words = discover(n)
    print(f'functions: {len(funcs)}  by source: {dict(Counter(funcs.values()))}')
    if '--census' in sys.argv:
        c, bad = census(n, words)
        print(f'instructions: {sum(c.values())}  undecodable words: {bad}  distinct mnemonics: {len(c)}')
        print(' '.join(f'{m}:{k}' for m, k in c.most_common()))
