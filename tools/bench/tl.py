# tl.py <flash700.bin> [since]: the timeline as text, one event a line, from flash read at 0x700000 (b43's 8 MB
# layout: the timeline is 0x20000 into it, 128 KB until 2026-12-25 and 256 since). tl.py --part <timeline.bin> [since]: from the partition alone (any
# layout; dumpall.py cuts it out).
import struct, sys, time
NAMES = {0:'SNAP',1:'CAPTURE',2:'OWNER',3:'CLOCK',4:'RUN',5:'GPAUSE',6:'WIN',7:'PRESS',8:'RESULT',9:'POWER',10:'BOOT',11:'JUMP',12:'STAGE',13:'SETTINGS',14:'LINE',15:'STATUS',16:'ACTION',17:'PROPOSE',18:'CONFIRM',19:'PLACE',20:'RESET',21:'CONNS'}
PART = len(sys.argv) > 1 and sys.argv[1] == '--part'
if PART:
    del sys.argv[1]
d = open(sys.argv[1], 'rb').read()
if not PART:
    d = d[0x20000:0x60000]
secs = []
for i in range(len(d) // 4096):
    m, seq = struct.unpack_from('<II', d, i * 4096)
    if m == 0x31474C54 and seq not in (0, 0xFFFFFFFF): secs.append((seq, i))
secs.sort()
ctx = {}; out = []
for seq, i in secs:
    s = d[i*4096:(i+1)*4096]; off = 16
    while off < 4096:
        n = s[off]
        if n == 0xFF or n < 6 or off + 1 + n > 4096: break
        b = s[off+1:off+1+n]; off += 1 + n
        if not (b[0] or b[1]): continue  # a sector's index (src/tlog.c), not an event
        o = b[0] | b[1] << 8; low = b[2] | b[3] << 8 | b[4] << 16; ty = b[5]; p = b[6:]
        t = 0
        if ty == 0 and len(p) >= 5:
            hi = int.from_bytes(p[:5], 'little'); t = hi << 24 | low; p = p[5:]
        elif ctx.get(o):
            c = ctx[o]; t = (c & ~0xFFFFFF) | low
            if t < c: t += 0x1000000
        if t: ctx[o] = t
        out.append((t, o, ty, p))
since = sys.argv[2] if len(sys.argv) > 2 else None
for t, o, ty, p in out:
    REF_NET, REF_WALL = 914952438, time.mktime((2026,12,11,10,30,0,0,0,-1))
    ts = time.strftime('%m-%d %H:%M:%S', time.localtime(REF_WALL + (t - REF_NET) / 1000)) if t else '?'
    if since and ts[6:] < since and ts[:5] != '12-11': continue
    print('%s %04X %-8s %s' % (ts, o, NAMES.get(ty, ty), p[:24].hex()))
