# cfgread.py names...: reads each button's settings characteristic (3) and prints its length, version, scan flags, report interval
import asyncio, sys
from bleak import BleakClient, BleakScanner
CFG = "5c0b0003-7a1e-4d2b-9f3a-6b1e2d3c4f50"
async def one(name):
    d = await BleakScanner.find_device_by_name(name, timeout=10)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=15) as c:
        b = await c.read_gatt_char(CFG)
        print(name, 'len', len(b), 'version', b[0], 'scan_flags', b[46] if len(b) > 46 else None, 'report_ds', b[47] if len(b) > 47 else None)
async def main():
    for n in sys.argv[1:]:
        try: await one(n)
        except Exception as e: print(n, "error", repr(e))
asyncio.run(main())
