# cmd.py <name> <hex bytes>: writes a command to the button's command characteristic
import asyncio, sys
from bleak import BleakClient, BleakScanner
CMD = "5c0b0004-7a1e-4d2b-9f3a-6b1e2d3c4f50"
async def main(name, data):
    d = await BleakScanner.find_device_by_name(name, timeout=10)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=15) as c:
        await c.write_gatt_char(CMD, data, response=True); print(name, 'sent', data.hex())
asyncio.run(main(sys.argv[1], bytes.fromhex(sys.argv[2])))
