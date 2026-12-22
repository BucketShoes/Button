# cfgread.py names...: reads each button's settings characteristic (3) and prints its length, version, scan flags, report interval
# and (version 9 on) the network's radio schedule
import asyncio, sys
from bleak import BleakClient, BleakScanner
CFG = "5c0b0003-7a1e-4d2b-9f3a-6b1e2d3c4f50"
async def one(name):
    d = await BleakScanner.find_device_by_name(name, timeout=10)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=15) as c:
        b = await c.read_gatt_char(CFG)
        print(name, 'len', len(b), 'version', b[0], 'scan_flags', b[46] if len(b) > 46 else None, 'report_ds', b[47] if len(b) > 47 else None)
        if b[0] >= 9 and len(b) >= 60:  # (config.h: 51 ftm_dir, 52 spans, 53 coded_every, 54 u32 stamp in 100 ms, 58 u16 by, 60 u16 span ms)
            span = int.from_bytes(b[60:62], 'little') if b[0] >= 10 and len(b) >= 62 else 1000
            print('  schedule:', ['auto', 'one way', 'both ways'][b[51]] if b[51] < 3 else b[51], 'spans', b[52], 'of', span, 'ms,',
                  'Coded every', b[53] or 'auto', 'stamp', int.from_bytes(b[54:58], 'little'), 'by %04X' % int.from_bytes(b[58:60], 'little'))
async def main():
    for n in sys.argv[1:]:
        try: await one(n)
        except Exception as e: print(n, "error", repr(e))
asyncio.run(main())
