"""The release's pipeline seed from a recorded cache: make_pipeline_seed.py [--mesa <nv map> <mesa map> <out mesa>]
<cache/graphics-pipelines.bin>... <out>

cache/graphics-pipelines.bin holds the pipeline states a PC's runs recorded (runtime/nvn/vulkan/exec.c
vk_pipeline_recipes_save): a header (version, recipe size, count, reserved, the GPU's pipeline cache UUID, a checksum
of the recipes) and the recipes - hashes of translated shaders and fixed-function state, nothing of the game itself.
The seed is their union (in the order first seen) with an all-zero UUID: exec.c load_pipeline_recipes keeps the
recipes another GPU supports, and the setup's shader step compiles them ahead (data/pipeline-seed.bin.zst, packed).

The recipes name translated shaders by key, so a change to the shader translator (runtime/nvn/maxwell/translate.c and
friends) leaves old recipes pointing at nothing - 0.5.0 shipped a seed recorded with 0.1.0's translator, 63% of it
unusable, and a new player's opening built ~700 pipelines while playing. tools/release.sh step 3b stops a release when
more than 5% are left out. To regenerate (2026-11-19, 8,315 recipes: 1 pipeline built in the opening instead of 828):
  1. Empty data roots linking the test copies' game files (mklink /J <root>\extracted <test copy>\extracted), one per
     game version, a build of the release's code.
  2. In each, record: a new game's opening into Cap Kingdom (A every 150 frames), then every kingdom by warp with
     walking, the camera, the pause menu and the map (CTOAD_PREPARE=0; the scripts were seedrun.sh in that session).
     Each root's cache/graphics-pipelines.bin then holds what was used.
  3. The old seed's recipes that still build: in one root, the old seed as cache/graphics-pipelines.bin and
     `CaptainToadRecomp --prepare-shaders all`, then `... recorded` with CTOAD_PREP_KEPT_OUT=<file>.
  4. make_pipeline_seed.py <root1 recipes> <root2 recipes> <kept file> <seed.bin>, then
     zstd -19 <seed.bin> -o data/pipeline-seed.bin.zst (the repository takes no file over 5 MB; the setup unpacks it).
  Remove the links with rmdir (never delete through them: that deletes the test copy's game files).

Mesa's drivers (Steam Deck, Legion Go...) get shaders written another way (translate.c maxwell_switch_break: 58% of
them), so their SPIR-V keys - and the recipes naming them - differ. The Mesa seed is the same recipes with that mode's
keys, from two preparations of the same game files on any GPU, one per mode, each with CTOAD_PREP_SPV_MAP=<file> (a
line per program: a name without the translator's mode, its vertex and fragment keys):
  CTOAD_SWITCH_BREAK=0 CTOAD_PREP_SPV_MAP=nvidia.map CaptainToadRecomp --prepare-shaders all   (an empty data root)
  CTOAD_SWITCH_BREAK=1 CTOAD_PREP_SPV_MAP=mesa.map   CaptainToadRecomp --prepare-shaders all   (another one)
  make_pipeline_seed.py --mesa nvidia.map mesa.map seed-mesa.bin <recipes>... seed.bin
then zstd -19 each: data/pipeline-seed.bin.zst and data/pipeline-seed-mesa.bin.zst (device.c prep_seed picks by mode).
Recipes recorded on a Mesa driver can be given too: their keys are already Mesa's, so in the other seed they are kept
as they are only where no NVIDIA recipe maps to them (see below).
"""
import struct
import sys

HEADER = struct.Struct('<4I16sQ')
MASK = (1 << 64) - 1


def hash_words(h, data):
    """exec.c hash_words: 64-bit little-endian words mixed in, then the tail bytes (FNV-1a), then folded."""
    n8 = len(data) // 8
    for (w,) in struct.iter_unpack('<Q', data[:n8 * 8]):
        h = ((h ^ w) * 0x9E3779B97F4A7C15) & MASK
        h ^= h >> 29
    for b in data[n8 * 8:]:
        h = ((h ^ b) * 0x100000001B3) & MASK
    return h ^ (h >> 32)


def read(path):
    raw = open(path, 'rb').read()
    version, size, count, _, uuid, checksum = HEADER.unpack_from(raw)
    assert version == 1 and len(raw) == HEADER.size + size * count, f'{path}: not a recipe file (v{version}, {size} x {count})'
    body = raw[HEADER.size:]
    return size, [body[i * size:(i + 1) * size] for i in range(count)], checksum, body


def read_map(path):
    """CTOAD_PREP_SPV_MAP lines: name, vertex key, fragment key (hex)"""
    m = {}
    for line in open(path):
        parts = line.split()
        if len(parts) == 3:
            m[int(parts[0], 16)] = (int(parts[1], 16), int(parts[2], 16))
    return m


def to_mesa(recipes, nv_map, mesa_map):
    """The recipes with the Mesa preparation's SPIR-V keys: by the program's mode-free name"""
    by_keys = {}
    for name, keys in nv_map.items():
        if name in mesa_map:
            by_keys[keys] = mesa_map[name]
    mesa_keys = set(mesa_map.values())
    out, seen, mapped, kept, lost = [], set(), 0, 0, 0
    for r in recipes:
        keys = struct.unpack_from('<2Q', r)
        if keys in by_keys:
            r2 = struct.pack('<2Q', *by_keys[keys]) + r[16:]
            mapped += 1
        elif keys in mesa_keys:  # (the same in both modes - a shader with no jump - or recorded on Mesa)
            r2 = r
            kept += 1
        else:
            lost += 1
            continue
        if r2 not in seen:
            seen.add(r2)
            out.append(r2)
    print(f'Mesa: {mapped} recipes converted, {kept} the same, {lost} without their programs in the maps')
    return out


def write(path, size, recipes):
    body = b''.join(recipes)
    with open(path, 'wb') as f:
        f.write(HEADER.pack(1, size, len(recipes), 0, bytes(16), hash_words(0, body)))
        f.write(body)
    print(f'{path}: {len(recipes)} recipes ({len(body) + HEADER.size:,} bytes)')


def main():
    args = sys.argv[1:]
    mesa = None
    if args[:1] == ['--mesa']:
        mesa, args = args[1:4], args[4:]
    *inputs, out = args
    size, seen, recipes = None, set(), []
    for p in inputs:
        s, rs, checksum, body = read(p)
        size = size or s
        assert s == size, f'{p}: recipe size {s}, others {size}'
        print(f'{p}: {len(rs)} recipes, checksum {"ok" if hash_words(0, body) == checksum else "DIFFERENT (hash_words?)"}')
        for r in rs:
            if r not in seen:
                seen.add(r)
                recipes.append(r)
    write(out, size, recipes)
    if mesa:
        nv_map, mesa_map = read_map(mesa[0]), read_map(mesa[1])
        print(f'maps: {len(nv_map)} programs (NVIDIA), {len(mesa_map)} (Mesa)')
        write(mesa[2], size, to_mesa(recipes, nv_map, mesa_map))


if __name__ == '__main__':
    main()
