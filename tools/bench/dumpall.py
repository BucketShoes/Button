# dumpall.py [usb serials...]: everything off each USB-connected button, before its rings wrap.
# Per button, dumps/<id>-<date>-<time>/ under the current folder:
#   lp_ram.bin      LP RAM, 16 KB at 0x50000000: the diag record, wake log, RTC game copy (survives the reset
#                   that esptool's connect does; read first, before the button runs again)
#   flash_full.bin  the whole 8 MB flash
#   and cut from it, by the tracker branch's partitions.csv: nvs.bin, scanlog.bin, wdtdump.bin, coredump.bin,
#   timeline.bin; diag.txt (tools/diag_read.py on nvs.bin) and timeline.txt (tl.py).
# Each button is reset twice (into the ROM bootloader, then a hard reset): it restarts as after a USB reset.
# Read-only: nothing is written to the buttons. Ports are found by USB serial number, never guessed.
# No arguments: every Espressif USB port. Several buttons run in parallel (one process each).
import os, subprocess, sys, time
from serial.tools import list_ports

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
OUT = os.getcwd()


def name_of(serial_no):
    # The USB serial is the chip's base MAC; the button's id (its BLE name's last 4 digits) is the BLE MAC's last
    # two bytes, which is the base MAC + 2.
    try:
        return '%04X' % ((int(serial_no.replace(':', ''), 16) + 2) & 0xFFFF)
    except ValueError:
        return serial_no[-4:]
PARTS = [('nvs.bin', 0x9000, 0x6000), ('scanlog.bin', 0x410000, 0x200000), ('wdtdump.bin', 0x610000, 0x10000),
         ('coredump.bin', 0x710000, 0x10000), ('timeline.bin', 0x720000, 0x20000)]
FLASH = 8 * 1024 * 1024


def one(serial_no):
    from esptool.cmds import detect_chip, dump_mem, read_flash, reset_chip, run_stub
    port = next((p.device for p in list_ports.comports() if p.serial_number == serial_no), None)
    if not port:
        print(serial_no, 'not connected'); return 1
    name = name_of(serial_no)
    out = os.path.join(OUT, 'dumps', '%s-%s' % (name, time.strftime('%Y-%m-%d-%H%M%S')))
    os.makedirs(out)
    t0 = time.time()
    esp = detect_chip(port)
    try:
        dump_mem(esp, 0x50000000, 16384, os.path.join(out, 'lp_ram.bin'))
        esp = run_stub(esp)
        read_flash(esp, 0, FLASH, os.path.join(out, 'flash_full.bin'), no_progress=True)
    finally:
        reset_chip(esp, 'hard-reset')
        esp._port.close()
    full = open(os.path.join(out, 'flash_full.bin'), 'rb').read()
    for fn, a, n in PARTS:
        open(os.path.join(out, fn), 'wb').write(full[a:a + n])
    open(os.path.join(out, 'flash700.bin'), 'wb').write(full[0x700000:0x740000])  # (what tl.py reads)
    for txt, cmd in [('diag.txt', [sys.executable, os.path.join(REPO, 'tools', 'diag_read.py'), os.path.join(out, 'nvs.bin')]),
                     ('timeline.txt', [sys.executable, os.path.join(HERE, 'tl.py'), os.path.join(out, 'flash700.bin')])]:
        r = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace', cwd=OUT)
        open(os.path.join(out, txt), 'w', encoding='utf-8').write(r.stdout + r.stderr)
    print('%s (%s): %s in %.0f s' % (name, port, os.path.relpath(out, OUT), time.time() - t0), flush=True)
    return 0


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--one':
        sys.exit(one(sys.argv[2]))
    serials = sys.argv[1:] or [p.serial_number for p in list_ports.comports() if p.vid == 0x303A and p.serial_number]
    procs = [subprocess.Popen([sys.executable, os.path.abspath(__file__), '--one', s], cwd=OUT) for s in serials]
    sys.exit(max([p.wait() for p in procs] or [0]))
