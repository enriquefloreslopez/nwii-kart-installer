import struct, sys
def yaz0(d):
    if d[:4] != b'Yaz0': return d
    size = struct.unpack('>I', d[4:8])[0]; out = bytearray(); p = 16
    while len(out) < size:
        code = d[p]; p += 1
        for i in range(8):
            if len(out) >= size: break
            if code & (0x80 >> i):
                out.append(d[p]); p += 1
            else:
                b1, b2 = d[p], d[p+1]; p += 2
                dist = ((b1 & 0xF) << 8 | b2) + 1
                n = b1 >> 4
                if n == 0: n = d[p] + 0x12; p += 1
                else: n += 2
                for _ in range(n): out.append(out[-dist])
    return bytes(out)
def u8(d):
    assert d[:4] == b'\x55\xAA\x38\x2D', d[:4]
    root = struct.unpack('>I', d[4:8])[0]
    def node(i):
        o = root + i*12
        t = d[o]; name = struct.unpack('>I', b'\0'+d[o+1:o+4])[0]
        a, b = struct.unpack('>II', d[o+4:o+12]); return t, name, a, b
    n = node(0)[3]; strtab = root + n*12
    def nm(off): e = d.index(b'\0', strtab+off); return d[strtab+off:e].decode('latin1')
    res = {}; stack = [(n, '')]; i = 1; path = ['']; ends = []
    dirs = [(n, '')]
    while i < n:
        while dirs and i >= dirs[-1][0]: dirs.pop()
        t, name, a, b = node(i)
        prefix = dirs[-1][1] if dirs else ''
        full = prefix + '/' + nm(name)
        if t == 1: dirs.append((b, full))
        else: res[full] = d[a:a+b]
        i += 1
    return res
if __name__ == '__main__':
    files = u8(yaz0(open(sys.argv[1],'rb').read()))
    pat = sys.argv[2] if len(sys.argv) > 2 else ''
    for k, v in files.items():
        if pat in k: print(len(v), k)

def u8_replace(d, repl):
    """Rebuild U8 archive `d` with files in `repl` (path -> bytes) replaced."""
    root = struct.unpack('>I', d[4:8])[0]
    hdr_size, data_off = struct.unpack('>II', d[8:16])
    n = struct.unpack('>I', d[root+8:root+12])[0]
    strtab = root + n*12
    def nm(off): e = d.index(b'\0', strtab+off); return d[strtab+off:e].decode('latin1')
    nodes = bytearray(d[root:root+hdr_size])
    data = bytearray(); dirs = []
    for i in range(1, n):
        while dirs and i >= dirs[-1][0]: dirs.pop()
        o = i*12; t = nodes[o]
        name = struct.unpack('>I', b'\0' + bytes(nodes[o+1:o+4]))[0]
        a, b = struct.unpack('>II', nodes[o+4:o+12])
        full = (dirs[-1][1] if dirs else '') + '/' + nm(name)
        if t == 1: dirs.append((b, full)); continue
        blob = repl.get(full, d[a:a+b])
        while len(data) % 32: data.append(0)
        struct.pack_into('>II', nodes, o+4, data_off + len(data), len(blob))
        data += blob
    out = bytearray(d[:root]) + nodes
    out += b'\0' * (data_off - len(out))
    return bytes(out + data)

def yaz0_store(d):
    """Yaz0 with literal-only groups: valid, no compression."""
    out = bytearray(b'Yaz0' + struct.pack('>I', len(d)) + b'\0' * 8)
    for i in range(0, len(d), 8):
        chunk = d[i:i+8]; out.append(0xFF); out += chunk
    return bytes(out)
