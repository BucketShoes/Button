"""Read the logs off every button connected over USB, into dumps/ (one folder per button).

    py tools/read_buttons.py            every Espressif USB port numbered above COM12 (as Upload All)
    py tools/read_buttons.py COM35      only these ports

Per button, in dumps/<MAC>-<date>-<time>/:
    nvs.bin        the NVS partition: settings, the fault list (each fault with its wake log)
    diag.txt       nvs.bin decoded by tools/diag_read.py
    timeline.bin   the "timeline" partition: the event log ring (src/tlog.c), every button's events as
                   this one holds them; raw (the page decodes events, see docs/timeline.js)
    coredump.bin   the coredump partition (erased if there's been no panic since it was cleared)

Reading resets each button (esptool puts it in its ROM bootloader, then a hard reset after). RTC RAM,
and so the diagnostics record and wake log, survives that reset; ordinary RAM does not. Read-only:
nothing is written to the button.
"""
import os
import re
import subprocess
import sys
import time

from serial.tools import list_ports
from esptool.cmds import detect_chip, read_flash, reset_chip, run_stub

ESPRESSIF_VID = 0x303A
MIN_COM = 12  # as custom_upload_all_min in platformio.ini
HERE = os.path.dirname(os.path.abspath(__file__))
DUMPS = os.path.join(HERE, '..', 'dumps')
REGIONS = [('nvs.bin', 0x9000, 0x6000), ('timeline.bin', 0x720000, 0x20000), ('coredump.bin', 0x710000, 0x10000)]


def ports(names):
    if names:
        return [n.upper() for n in names]
    out = []
    for p in list_ports.comports():
        m = re.fullmatch(r'COM(\d+)', p.device or '')
        if m and int(m.group(1)) > MIN_COM and p.vid == ESPRESSIF_VID:
            out.append((int(m.group(1)), p.device))
    return [d for _, d in sorted(out)]


def read_one(port):
    esp = detect_chip(port)
    try:
        mac = ''.join('%02X' % b for b in esp.read_mac())
        folder = os.path.normpath(os.path.join(DUMPS, '%s-%s' % (mac, time.strftime('%Y-%m-%d-%H%M%S'))))
        os.makedirs(folder)
        esp = run_stub(esp)
        for name, addr, size in REGIONS:
            print('  %s: %s' % (port, name))
            read_flash(esp, addr, size, os.path.join(folder, name), no_progress=True)
    finally:
        reset_chip(esp, 'hard-reset')
        esp._port.close()
    diag = subprocess.run([sys.executable, os.path.join(HERE, 'diag_read.py'), os.path.join(folder, 'nvs.bin')],
                          capture_output=True, text=True, encoding='utf-8', errors='replace')
    with open(os.path.join(folder, 'diag.txt'), 'w', encoding='utf-8') as f:
        f.write(diag.stdout + diag.stderr)
    return folder


def main():
    todo = ports(sys.argv[1:])
    if not todo:
        print('No Espressif USB ports above COM%d.' % MIN_COM)
        return 1
    print('Reading:', ', '.join(todo))
    done, failed = [], []
    for port in todo:
        try:
            done.append((port, read_one(port)))
        except Exception as e:  # one button failing shouldn't stop the rest
            print('  %s failed: %s' % (port, e))
            failed.append(port)
    print()
    for port, folder in done:
        print('%s -> %s' % (port, os.path.relpath(folder)))
    if failed:
        print('Failed:', ', '.join(failed))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
