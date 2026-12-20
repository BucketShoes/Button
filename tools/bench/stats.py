# stats.py <name>: reads characteristic 8 (stats since start, per set: on, auto-off, off, phone/USB)
import asyncio, sys, struct, time
from bleak import BleakClient, BleakScanner
U = "5c0b0008-7a1e-4d2b-9f3a-6b1e2d3c4f50"
SETS = ['on', 'auto-off', 'off', 'phone/USB']
async def main(name):
    d = await BleakScanner.find_device_by_name(name, timeout=15)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=30) as c:
        b = await c.read_gatt_char(U)
    w, n = b[1], b[2]
    for i in range(n):
        v = struct.unpack_from('<%dI' % w, b, 4 + i * w * 4)
        ms, wakes, awake = v[0], v[1], v[2]
        print('%s %s %-9s %7.0f s  wakes %8d  awake %5.1f %%  hist %s  scans %d' % (time.strftime('%H:%M:%S'), name, SETS[i], ms / 1000, wakes, 100 * awake / ms if ms else 0, v[3:11], v[17]))
asyncio.run(main(sys.argv[1]))
