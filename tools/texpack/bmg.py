"""Minimal BMG (MESGbmg1) reader/writer: INF1 offsets + DAT1 UTF-16BE text."""
import struct

def sections(d):
    off = 0x20
    out = {}
    while off + 8 <= len(d):
        magic, size = d[off:off+4], struct.unpack('>I', d[off+4:off+8])[0]
        if size == 0: break
        out[magic] = (off, size)
        off += size
    return out

def messages(d):
    s = sections(d)
    io, _ = s[b'INF1']; do, ds = s[b'DAT1']
    n, esz = struct.unpack('>HH', d[io+8:io+12])
    dat = d[do+8:do+ds]
    res = []
    for i in range(n):
        e = io + 16 + i * esz
        off = struct.unpack('>I', d[e:e+4])[0]
        end = off
        while end + 1 < len(dat):
            c = struct.unpack('>H', dat[end:end+2])[0]
            if c == 0: break
            if c == 0x1A: end += dat[end+2]
            else: end += 2
        res.append((i, off, dat[off:end]))
    return res

def text(raw):
    out = []; i = 0
    while i + 1 < len(raw):
        c = struct.unpack('>H', raw[i:i+2])[0]
        if c == 0x1A: out.append('{tag}'); i += raw[i+2]
        else: out.append(chr(c)); i += 2
    return ''.join(out)

def replace(d, old, new):
    """Return BMG bytes with `old` replaced by `new` in every message."""
    s = sections(d)
    io, isz = s[b'INF1']; do, ds = s[b'DAT1']
    n, esz = struct.unpack('>HH', d[io+8:io+12])
    o, nn = old.encode('utf-16-be'), new.encode('utf-16-be')
    dat = bytearray(b'\0\0')  # offset 0 = empty message, as Nintendo's files
    offs = {}
    inf = bytearray(d[io:io+isz])
    for i, off, raw in messages(d):
        if off == 0 and not raw:
            continue
        key = raw
        if key not in offs:
            offs[key] = len(dat)
            dat += raw.replace(o, nn) + b'\0\0'
        struct.pack_into('>I', inf, 16 + i * esz, offs[key])
    while (len(dat) + 8) % 32: dat += b'\0'
    datsec = b'DAT1' + struct.pack('>I', len(dat) + 8) + bytes(dat)
    body = bytearray()
    for magic, (so, sz) in sorted(s.items(), key=lambda kv: kv[1][0]):
        if magic == b'INF1': body += inf
        elif magic == b'DAT1': body += datsec
        else: body += d[so:so+sz]
    hdr = bytearray(d[:0x20])
    struct.pack_into('>I', hdr, 8, 0x20 + len(body))
    return bytes(hdr + body)
