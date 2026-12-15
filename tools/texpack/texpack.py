"""Build a texture pack: replacement PNGs named after the hash the runtime
computes over a texture's raw GX data (texture_cache_gl.cpp, texpack_hash).

Also writes disc-file overrides (overrides/files/...) whose controller
messages say "Xbox Series" instead of "Nintendo GameCube".

usage: texpack.py <extracted game dir> <textures out dir> [<overrides out dir>]
"""
import os, shutil, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from u8 import u8, yaz0, u8_replace, yaz0_store
import bmg

HERE = os.path.dirname(os.path.abspath(__file__))
# (archive, texture name) -> replacement PNG
PACK = {
    'tt_gccon_body.tpl': 'xbox/gccon_body.png',
    'tt_gccon_light.tpl': 'xbox/gccon_light.png',
    'fm_gc_con_new_a.tpl': 'xbox/fm_gc_con_new_a.png',
    'fm_gc_con_new_l.tpl': 'xbox/fm_gc_con_new_l.png',
    'fm_gc_con_new_r.tpl': 'xbox/fm_gc_con_new_r.png',
}
ARCHIVES = ['Scene/UI/Race.szs', 'Scene/UI/Title.szs']
BLOCK = {0: (8, 8, 4), 1: (8, 4, 8), 2: (8, 4, 8), 3: (4, 4, 16), 4: (4, 4, 16), 5: (4, 4, 16),
         6: (4, 4, 32), 8: (8, 8, 4), 9: (8, 4, 8), 10: (4, 4, 16), 14: (8, 8, 4)}

def data_size(w, h, fmt):
    bw, bh, bpp = BLOCK[fmt]
    return ((w + bw - 1) // bw) * ((h + bh - 1) // bh) * bw * bh * bpp // 8

def fnv64(b):
    h = 14695981039346656037; m = (1 << 64) - 1; i = 0
    for i in range(0, len(b) - len(b) % 8, 8):
        h = ((h ^ struct.unpack_from('<Q', b, i)[0]) * 1099511628211) & m
    for c in b[len(b) - len(b) % 8:]:
        h = ((h ^ c) * 1099511628211) & m
    return h

def tpl_images(data):
    n, tab = struct.unpack('>II', data[4:12])
    for i in range(n):
        ih, _ = struct.unpack('>II', data[tab + 8 * i:tab + 8 * i + 8])
        h, w, fmt, off = struct.unpack('>HHII', data[ih:ih + 12])
        yield w, h, fmt, data[off:off + data_size(w, h, fmt)]

def main(game, out):
    os.makedirs(out, exist_ok=True)
    done = set()
    for arc in ARCHIVES:
        files = u8(yaz0(open(os.path.join(game, 'files', arc), 'rb').read()))
        for path, data in files.items():
            name = path.rsplit('/', 1)[-1]
            if name not in PACK: continue
            for w, h, fmt, raw in tpl_images(data):
                key = fnv64(raw)
                dst = os.path.join(out, f'tex_{w}x{h}_{fmt}_{key:016x}.png')
                if dst in done: continue
                done.add(dst)
                shutil.copyfile(os.path.join(HERE, PACK[name]), dst)
                print(f'{arc}:{path} -> {os.path.basename(dst)}')

# Spanish (_M), English (_U) and French (_Q) message archives.
TEXT = {'Nintendo GameCube': 'Xbox Series', 'GameCube': 'Xbox Series'}

def overrides(game, out):
    ui = os.path.join(game, 'files', 'Scene', 'UI')
    for f in sorted(os.listdir(ui)):
        if not f.endswith(('_M.szs', '_U.szs', '_Q.szs')): continue
        raw = open(os.path.join(ui, f), 'rb').read()
        files = u8(yaz0(raw)); repl = {}
        for path, data in files.items():
            if not path.endswith('.bmg'): continue
            new = data
            for old, rep in TEXT.items():
                if old.encode('utf-16-be') in new: new = bmg.replace(new, old, rep)
            if new != data and bmg.messages(new):
                repl[path] = new
        if not repl: continue
        dst = os.path.join(out, 'files', 'Scene', 'UI', f)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        open(dst, 'wb').write(yaz0_store(u8_replace(yaz0(raw), repl)))
        print('override', f, list(repl))

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
    if len(sys.argv) > 3:
        overrides(sys.argv[1], sys.argv[3])
