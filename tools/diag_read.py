"""Decode the button's diagnostics (src/diag.c, diag_t) from an LP RAM dump or the NVS copy.

    py tools/diag_read.py lp.bin            LP RAM read over JTAG (0x50000000, any length that holds it)
    py tools/diag_read.py nvs.bin           the NVS partition (esptool read-flash 0x9000 0x6000 nvs.bin):
                                            the fault list, each entry with its wake log

The record is found by its magic, so the address doesn't matter. Keep the layout in step with diag.c.
"""
import struct
import sys

MAGIC = 0xD1A90003
RING = 48
RESET = ['unknown', 'power-on', 'ext', 'sw', 'panic', 'int-wdt', 'task-wdt', 'wdt', 'deep-sleep', 'brown-out',
         'sdio', 'usb', 'jtag', 'efuse', 'glitch', 'cpu-lockup']
PWR = ['on', 'peek', 'off', 'auto']
DEEP = ['shipping', 'low', 'dead', 'over']
COME = {1: 'restored', 2: 'new firmware', 3: 'intent on', 4: 'intent off', 5: 'shipping', 6: 'deep-sleep wake'}
RADIO = {1: 'start', 2: 'nimble_port_init', 3: 'port init done', 4: 'gatt', 5: 'host task', 6: 'mesh', 7: 'done'}
USB = {0: 'power gone', 1: 'power appeared', 3: 'awake-for-USB lock on', 4: 'awake-for-USB lock off'}
REC = ['radio started after a fault', 'recovery deep sleep', 'woke from recovery sleep', 'on-style start (lights, then radio)',
       'radio left off', 'turned on by a press: radio tried again']
FLAGS = ['usb', 'periph', 'pwr_en', 'audio', 'radio', 'usb_lock', 'usb_host']


def name(lst, i):
    return lst[i] if isinstance(lst, list) and 0 <= i < len(lst) else lst.get(i, str(i)) if isinstance(lst, dict) else str(i)


def flags(f):
    return ','.join(n for i, n in enumerate(FLAGS) if f >> i & 1) or '-'


def hb(b, o):
    ms, pwr, step, fl, _ = struct.unpack_from('<IBBBB', b, o)
    return '%.1f s, %s, radio step %s, %s' % (ms / 1000, name(PWR, pwr), name(RADIO, step) if step else '-', flags(fl))


def event(kind, a, b):
    if kind == 1: return 'start: reset %s, boot %d' % (name(RESET, a), b)
    if kind == 2: return 'start went: %s (intent %d, restored %s)' % (name(COME, b & 0xFF), a, 'none' if b >> 8 == 0xFF else name(PWR, b >> 8))
    if kind == 3: return 'power %s -> %s' % (name(PWR, a), name(PWR, b))
    if kind == 4: return 'USB %s, VBUS %d mV' % (name(USB, a), b)
    if kind == 5: return 'PWR_EN %s' % ('high' if a else 'low')
    if kind == 6: return 'sound slot %d, %d notes' % (a, b) if b else 'sound slot %d stopped' % a
    if kind == 7: return 'radio: %s' % name(RADIO, a)
    if kind == 8: return 'battery rest %d mV' % b
    if kind == 9: return 'deep sleep %s%s' % (name(DEEP, a), ' (straight back)' if b else '')
    if kind == 10: return 'RADIO START HUNG at %s (start after reset %s)' % (name(RADIO, a), name(RESET, b))
    if kind == 11: return 'test %d' % a
    if kind == 12: return 'volume %d' % b
    if kind == 13: return 'rest %d mV: %s' % (b, 'first reading since overdischarge still under it: back' if a == 255 else 'under overdischarge, reading %d in a row' % a if a else 'at or over it: run ended')
    if kind == 14: return 'radio recovery: %s, faults in a row %d' % (name(REC, a), b)
    if kind == 15: return 'BLE BUFFERS STARVED 30 s, restarting: %d links, %d controller credits' % (a, b)
    if kind == 16: return 'CRASH (reset reason %d) with light sleep allowed while on: stay awake while on set again' % a
    return 'kind %d: %d %d' % (kind, a, b)


WLOG_DEEP = ['ship', 'low', 'dead', 'over']


def went(w):
    r = ' +radio' if w & 0x80 else ''
    w &= 0x7f
    if w == 0: return 'running' + r
    if 1 <= w <= 4: return 'deep ' + WLOG_DEEP[w - 1] + r
    if 5 <= w <= 8: return 'back ' + WLOG_DEEP[w - 5] + r
    return {9: 'peek', 10: 'on', 11: 'off', 12: 'auto'}.get(w, str(w)) + r


def wake_log(b):
    """The wake log characteristic's value (main.c wake_log_read): v1, count, size, 0, LP ms now, entries."""
    if len(b) < 8 or b[0] != 1:
        print('  (no wake log)')
        return
    n, size = b[1], b[2]
    now, = struct.unpack_from('<I', b, 4)
    print('  wake log, LP time then %.1f s, oldest first:' % (now / 1000))
    for i in range(n):
        ms, rs, cause, pins, frm, w, mv10, awake = struct.unpack_from('<IBBBBBBH', b, 8 + i * size)
        pc, = struct.unpack_from('<I', b, 8 + i * size + 12) if size >= 16 else (0,)  # (from 2026-12-20)
        print('    %9.1f s  reset %-10s cause %2d pins %02x from %x/%d  went %-14s %s  awake %d ms%s'
              % (ms / 1000, name(RESET, rs), cause, pins, frm & 15, frm >> 4, went(w),
                 '%d mV' % (2500 + mv10 * 10) if mv10 else '-', awake, '  PC %08x' % pc if pc else ''))


def diag(b):
    magic, check, head, count, boot_reset = struct.unpack_from('<IIHHI', b, 0)
    if head >= RING or count > RING:
        print('record looks corrupt (head %d, count %d)' % (head, count))
        return
    print('this start: reset %s; %d events' % (name(RESET, boot_reset), count))
    print('heartbeat: %s' % hb(b, 400))
    bod_n, = struct.unpack_from('<I', b, 408)
    bod_ticks, bod_ms = struct.unpack_from('<QI', b, 416)
    bod_head, = struct.unpack_from('<H', b, 436)
    r0, r1 = struct.unpack_from('<II', b, 440)
    if bod_n:
        print('brown-outs since power-on: %d; the last at %.1f s (raw %d ticks), heartbeat then: %s; BOD ctrl %08x raw %08x'
              % (bod_n, bod_ms / 1000, bod_ticks, hb(b, 428), r0, r1))
    hang_n, hang_ms, hang_step, hang_reset = struct.unpack_from('<IIBB', b, 448)
    regs = struct.unpack_from('<8I', b, 460)
    if hang_n:
        print('radio-start hangs: %d; the last at %.1f s, step %s, start after reset %s' % (hang_n, hang_ms / 1000, name(RADIO, hang_step), name(RESET, hang_reset)))
        for a, v in zip([0x600A00C0, 0x600A00CC, 0x600B2C00, 0x600B2C10, 0x60096110, 0x600AF018, 0x600B0068, 0x600B007C], regs):
            print('  %08x = %08x' % (a, v))
    print('events, oldest first:')
    for i in range(count):
        ms, kind, a, bb = struct.unpack_from('<IBBH', b, 16 + 8 * ((head + RING - count + i) % RING))
        mark = '  <- brown-out after this' if bod_n and (head + RING - count + i + 1) % RING == bod_head and i < count else ''
        print('  %10.1f s  %s%s' % (ms / 1000, event(kind, a, bb), mark))



FAULT_MAGIC = 0xFA017001
FAULT_WLOG = 256


def main(path):
    d = open(path, 'rb').read()
    faults = []
    o = d.find(struct.pack('<I', FAULT_MAGIC))
    while o >= 0:
        faults.append(o)
        o = d.find(struct.pack('<I', FAULT_MAGIC), o + 4)
    if faults:
        for o in sorted(faults, key=lambda o: struct.unpack_from('<I', d, o + 4)[0]):
            index, wlen = struct.unpack_from('<II', d, o + 4)
            print('=== fault %d' % (index + 1))
            wake_log(d[o + 12:o + 12 + wlen])
            diag(d[o + 12 + FAULT_WLOG + 4:])  # (diag_t is 8-aligned: 4 bytes of padding)
            print()
        return
    o = d.find(struct.pack('<I', MAGIC))
    if o < 0:
        sys.exit('no diagnostics record or fault list in %s' % path)
    diag(d[o:])


if __name__ == '__main__':
    main(sys.argv[1])
