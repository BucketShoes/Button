# cfgset.py <name> <scan_flags> [wifi_tx_qdbm]: reads the settings, changes the scan flags (and, given, the Wi-Fi
# power in 0.25 dBm, one of 8 20 28 34 44 52 56 60 66 72 80: 8 = 2 dBm, the lowest; config version 8 on), writes them back
import asyncio, sys
from bleak import BleakClient, BleakScanner
CFG = "5c0b0003-7a1e-4d2b-9f3a-6b1e2d3c4f50"
async def main(name, flags, tx):
    d = await BleakScanner.find_device_by_name(name, timeout=10)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=15) as c:
        b = bytearray(await c.read_gatt_char(CFG)); b[46] = flags
        if tx is not None:
            if b[0] < 8 or len(b) < 51: print(name, 'config version', b[0], 'has no Wi-Fi power'); return
            b[50] = tx
        await c.write_gatt_char(CFG, bytes(b), response=True)
        b2 = await c.read_gatt_char(CFG)
        print(name, 'scan_flags now', b2[46], *(['wifi_tx_qdbm now', b2[50]] if len(b2) > 50 else []))
asyncio.run(main(sys.argv[1], int(sys.argv[2]), int(sys.argv[3]) if len(sys.argv) > 3 else None))
