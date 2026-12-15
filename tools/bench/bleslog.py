# bleslog.py <ble name> <out dir> [last N sectors]: downloads a button's scan log over BLE (as the page's Download: frame 13
# requests, frame 14 answers on characteristic 6, design/ble-protocol.md) into <out dir>/scanlog.bin, each sector
# at its own 4096-byte place padded with 0xFF, so the scan-log readers (ftmtest.py, blewifi.py, sl.py) read it.
import asyncio, struct, sys, os, time
from bleak import BleakClient, BleakScanner
FR = "5c0b0006-7a1e-4d2b-9f3a-6b1e2d3c4f50"
async def main(name, out):
    d = await BleakScanner.find_device_by_name(name, timeout=15)
    if not d: sys.exit(name + ' not found')
    q = asyncio.Queue()
    async with BleakClient(d, timeout=20) as c:
        await c.start_notify(FR, lambda h, b: q.put_nowait(bytes(b)) if len(b) > 6 and b[1] == 14 else None)
        await c.write_gatt_char(FR, bytes([2, 1, 0, 0, 0, 0]) + struct.pack('<HBB', 0xB0B0, 2, 0), response=True)
        async def req(body): await c.write_gatt_char(FR, bytes([2, 13, 0, 0, 0, 0]) + bytes(body), response=True)
        async def get(t=6):
            return await asyncio.wait_for(q.get(), t)
        info = None
        for _ in range(5):
            await req([0])
            try:
                while True:
                    b = await get()
                    if b[6] == 0: info = struct.unpack_from('<IIIHI', b, 7); break
            except asyncio.TimeoutError: continue
            if info: break
        if not info: sys.exit('no info')
        epoch, lo, hi, used, size = info
        print(name, 'epoch %d seq %d..%d, %d sectors used, partition %d bytes' % info, flush=True)
        img = bytearray(b'\xff' * size); after, n, t0, tries = 0, 0, time.time(), 0
        if len(sys.argv) > 3: after = max(0, hi - int(sys.argv[3]))
        while True:
            await req([1] + list(struct.pack('<I', after)))
            parts, seq = {}, None
            try:
                while True:
                    b = await get()
                    if b[6] == 1:
                        s, off = struct.unpack_from('<IH', b, 7)
                        if seq is None: seq = s
                        if s == seq: parts[off] = b[13:]
                    elif b[6] == 2:
                        s, ln = struct.unpack_from('<IH', b, 7)
                        sec = bytearray(b'\xff' * ln)
                        for off, p in parts.items(): sec[off:off + len(p)] = p[:max(0, ln - off)]
                        if sum(len(p) for p in parts.values()) < ln: raise asyncio.TimeoutError
                        break
                    elif b[6] == 3: seq = None; break
            except asyncio.TimeoutError:
                tries += 1
                if tries > 8: sys.exit('gave up after %d sectors' % n)
                continue
            tries = 0
            if seq is None: break
            idx = n % (size // 4096)  # placed in download order; the readers sort by seq
            img[idx * 4096: idx * 4096 + len(sec)] = sec
            after = s; n += 1
            if n % 25 == 0: print(name, n, 'of', used, 'sectors, %.0f s' % (time.time() - t0), flush=True)
        os.makedirs(out, exist_ok=True)
        open(os.path.join(out, 'scanlog.bin'), 'wb').write(img)
        print(name, 'done:', n, 'sectors in %.0f s ->' % (time.time() - t0), out)
asyncio.run(main(sys.argv[1], sys.argv[2]))
