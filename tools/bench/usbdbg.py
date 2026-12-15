# usbdbg.py <ble name> [sub [args hex]]: op 26 (USB debugging, design/ble-protocol.md) to one button, then reads its
# USB status (characteristic 11) and prints it decoded. With no sub: the status only.
#   1 <mode 00|01|02>  2 <pulls hex, ff: override off>  3 <00|01 pad>  4 <00|01 bus clock>  5 (block reset)
#   6 [<ms u16 little-endian hex>] (off the bus)  7 <00|01 pull-up strength>
import asyncio, sys, struct
from bleak import BleakClient, BleakScanner
CMD = "5c0b0004-7a1e-4d2b-9f3a-6b1e2d3c4f50"; ST = "5c0b000b-7a1e-4d2b-9f3a-6b1e2d3c4f50"
def show(b):
    v, mode, lock, usb, vbus, conf0, clk, rst, f0, f1, brst, conn, raw, sub, arg, ago, _, up = struct.unpack('<BBBBHIBBHHBBIBBHHI', b[:32])
    print('mode %d (0 keep awake on USB, 1 always, 2 ignored), lock held %d, USB power %d (VBUS %d mV)' % (mode, lock, usb, vbus))
    print('clock %d, in reset %d; conf0 %08x: pad %d, override %d (D+ up %d down %d, D- up %d down %d), pull-up strong %d' % (
        clk, rst, conf0, conf0 >> 9 & 1, conf0 >> 2 & 1, conf0 >> 3 & 1, conf0 >> 4 & 1, conf0 >> 5 & 1, conf0 >> 6 & 1, conf0 >> 7 & 1))
    print('SOF %d then %d (%s), bus reset %d, IDF connected %d, int_raw %08x; last sub %d (%d) %s s ago; up %d s' % (
        f0, f1, 'frames coming' if f0 != f1 else 'no frames', brst, conn, raw, sub, arg, ago if ago != 0xFFFF else '-', up))
async def main():
    name = sys.argv[1]
    d = await BleakScanner.find_device_by_name(name, timeout=15)
    if not d: sys.exit(name + ' not found')
    async with BleakClient(d, timeout=20) as c:
        if len(sys.argv) > 2:
            data = bytes([26, int(sys.argv[2])]) + (bytes.fromhex(sys.argv[3]) if len(sys.argv) > 3 else b'')
            await c.write_gatt_char(CMD, data, response=True); print(name, 'sent', data.hex())
            await asyncio.sleep(0.3)
        show(await c.read_gatt_char(ST))
asyncio.run(main())
