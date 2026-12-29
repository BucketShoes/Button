# dumpall.py [usb serials or ports...]: everything off each USB-connected button, before its rings wrap.
# Per button, dumps/<id>-<date>-<time>/ under the current folder:
#   lp_ram.bin      LP RAM, 16 KB at 0x50000000: the diag record, wake log, RTC game copy (survives the reset
#                   that esptool's connect does; read first, before the button runs again)
#   flash_full.bin  the whole flash (its size as the chip reports it: 8 MB on b43, 4 MB on a XIAO or DevKitM-1)
#   and cut from it, by the partition table in that flash (so any board's layout): nvs.bin, scanlog.bin,
#   wdtdump.bin, coredump.bin, timeline.bin (each one the board has); diag.txt (tools/diag_read.py on nvs.bin)
#   and timeline.txt (tl.py --part on timeline.bin).
# Each button is reset twice (into the ROM bootloader, then a hard reset): it restarts as after a USB reset.
# Read-only: nothing is written to the buttons. Ports are found by USB serial number, never guessed.
# No arguments: every Espressif USB port. Several buttons run in parallel (one process each). A board on a UART
# bridge (a DevKit's CP210x port) isn't an Espressif port: give its USB serial number.
import os, struct, subprocess, sys, time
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
PARTS = ['nvs', 'scanlog', 'wdtdump', 'coredump', 'timeline']  # by name, cut into <name>.bin
PT_OFFSET = 0x8000


def partitions(full):
    # The partition table: 32-byte entries (magic AA 50, type, subtype, offset, size, name), up to the MD5 entry
    # (EB EB) or blank flash.
    out = {}
    for i in range(PT_OFFSET, PT_OFFSET + 0xC00, 32):
        e = full[i:i + 32]
        if e[:2] != b'\xaa\x50':
            break
        off, size = struct.unpack_from('<II', e, 4)
        out[e[12:28].split(b'\0')[0].decode('ascii', 'replace')] = (off, size)
    return out


def one(serial_no):
    from esptool.cmds import detect_chip, detect_flash_size, dump_mem, read_flash, reset_chip, run_stub
    port = next((p.device for p in list_ports.comports() if serial_no in (p.serial_number, p.device)), None)
    if not port:
        print(serial_no, 'not connected'); return 1
    t0 = time.time()
    esp = detect_chip(port)
    # Named by the chip's own address: Windows can list a port with another button's serial number after a replug.
    name = name_of(''.join('%02X' % x for x in esp.read_mac()))
    out = os.path.join(OUT, 'dumps', '%s-%s' % (name, time.strftime('%Y-%m-%d-%H%M%S')))
    os.makedirs(out)
    try:
        dump_mem(esp, 0x50000000, 16384, os.path.join(out, 'lp_ram.bin'))
        esp = run_stub(esp)
        flash_size = detect_flash_size(esp)  # e.g. '4MB'
        flash = int(flash_size[:-2]) * 1024 * 1024
        read_flash(esp, 0, flash, os.path.join(out, 'flash_full.bin'), no_progress=True)
    finally:
        reset_chip(esp, 'hard-reset')
        esp._port.close()
    full = open(os.path.join(out, 'flash_full.bin'), 'rb').read()
    table = partitions(full)
    for n in PARTS:
        if n in table:
            a, size = table[n]
            open(os.path.join(out, n + '.bin'), 'wb').write(full[a:a + size])
    jobs = []
    if 'nvs' in table:
        jobs.append(('diag.txt', [sys.executable, os.path.join(REPO, 'tools', 'diag_read.py'), os.path.join(out, 'nvs.bin')]))
    if 'timeline' in table:
        jobs.append(('timeline.txt', [sys.executable, os.path.join(HERE, 'tl.py'), '--part', os.path.join(out, 'timeline.bin')]))
    for txt, cmd in jobs:
        r = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace', cwd=OUT)
        open(os.path.join(out, txt), 'w', encoding='utf-8').write(r.stdout + r.stderr)
    print('%s (%s, %s): %s in %.0f s' % (name, port, flash_size, os.path.relpath(out, OUT), time.time() - t0), flush=True)
    return 0


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--one':
        sys.exit(one(sys.argv[2]))
    serials = sys.argv[1:] or [p.serial_number for p in list_ports.comports() if p.vid == 0x303A and p.serial_number]
    procs = [subprocess.Popen([sys.executable, os.path.abspath(__file__), '--one', s], cwd=OUT) for s in serials]
    sys.exit(max([p.wait() for p in procs] or [0]))
