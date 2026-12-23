# cfgread.py names...: reads each button's settings characteristic (3) and prints its length, version, scan flags, report interval
# and (version 11 on) the network's radio schedule
import asyncio, sys
from bleak import BleakClient, BleakScanner
CFG = "5c0b0003-7a1e-4d2b-9f3a-6b1e2d3c4f50"
async def one(name):
    d = await BleakScanner.find_device_by_name(name, timeout=10)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=15) as c:
        b = await c.read_gatt_char(CFG)
        print(name, 'len', len(b), 'version', b[0], 'scan_flags', b[46] if len(b) > 46 else None, 'report_ds', b[47] if len(b) > 47 else None)
        if b[0] >= 11 and len(b) >= 67:  # (config.h: 51 ftm_dir, 52 mesh_phase, 53 tracker_periods, 54 mesh_every, 55 u16 period ms, 57 u16 by, 59 i64 ms)
            print('  schedule: FTM', ['auto', 'one way', 'both ways'][b[51]] if b[51] < 3 else b[51],
                  'tracker', b[53], 'x', int.from_bytes(b[55:57], 'little'), 'ms, mesh scan every', b[54] or 'auto',
                  ['inserted', 'in place of FTM', 'during the tracker scan'][b[52]] if b[52] < 3 else b[52],
                  'stamp', int.from_bytes(b[59:67], 'little', signed=True), 'by %04X' % int.from_bytes(b[57:59], 'little'))
        elif b[0] in (9, 10):
            print('  schedule: a trial version (9-10), read as the defaults by version 11')
async def main():
    for n in sys.argv[1:]:
        try: await one(n)
        except Exception as e: print(n, "error", repr(e))
asyncio.run(main())
