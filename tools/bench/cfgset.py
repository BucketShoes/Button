# cfgset.py <name> <scan_flags>: reads the settings, changes the scan flags, writes them back
import asyncio, sys
from bleak import BleakClient, BleakScanner
CFG = "5c0b0003-7a1e-4d2b-9f3a-6b1e2d3c4f50"
async def main(name, flags):
    d = await BleakScanner.find_device_by_name(name, timeout=10)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=15) as c:
        b = bytearray(await c.read_gatt_char(CFG)); b[46] = flags
        await c.write_gatt_char(CFG, bytes(b), response=True)
        b2 = await c.read_gatt_char(CFG); print(name, 'scan_flags now', b2[46])
asyncio.run(main(sys.argv[1], int(sys.argv[2])))
