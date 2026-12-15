# state.py names...: reads each button's state characteristic (uptime, restarts, reset reason, power, USB)
import asyncio, sys, struct, time
from bleak import BleakClient, BleakScanner
ST = "5c0b0002-7a1e-4d2b-9f3a-6b1e2d3c4f50"
RR = {1:'poweron',3:'sw',4:'panic',5:'int_wdt',6:'task_wdt',7:'wdt',8:'deepsleep',9:'brownout',10:'sdio',11:'usb',12:'jtag',13:'efuse',14:'pwr_glitch',15:'cpu_lockup'}
async def one(name):
    d = await BleakScanner.find_device_by_name(name, timeout=10)
    if not d: print(name, 'not found'); return
    async with BleakClient(d, timeout=15) as c:
        b = await c.read_gatt_char(ST)
        vsys, vbus = struct.unpack_from('<HH', b, 16)
        rr, up, boots, pw = b[23], *struct.unpack_from('<II', b, 24), b[32]
        print('%s %s uptime %ds restarts %d last reset %s power %d vsys %d vbus %d usbflag %d conns %d' % (time.strftime('%H:%M:%S'), name, up, boots, RR.get(rr, rr), pw, vsys, vbus, (b[1] >> 5) & 1, b[22]))
async def main():
    for n in sys.argv[1:]:
        try: await one(n)
        except Exception as e: print(n, 'error', repr(e))
asyncio.run(main())
