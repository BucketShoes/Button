# PlatformIO extra script: an "Upload All" target that builds once and writes the same firmware to
# every connected button, one after the other.
#
# Which ports: Espressif USB (VID 0x303A, the C6's own USB Serial/JTAG) numbered above COM12
# (custom_upload_all_min in platformio.ini), so lower-numbered ports and other USB serial
# devices are never touched.
#
# Boards can be plugged in one at a time: after each upload it looks again, and once nothing is left
# it waits WAIT_S for one more to appear before finishing (any key in its terminal finishes at once).
# A board is known by its USB serial number (its MAC), so one that comes back after its reset isn't
# written twice. A port that has gone by the
# time its turn comes is skipped and listed at the end, not counted as a failure.
#
#   pio run -e button -t upload_all            (or Project Tasks > Custom > Upload All in VS Code)
#   set UPLOAD_ALL_DRY=1 first to only print the ports and the command
#
# Each board gets exactly what the normal Upload writes (bootloader, partition table, app, and the
# audio partition per custom_audio, see audio_flash.py).
#
# The flash log: every successful write, by Upload All or the normal Upload, adds a line to
# %USERPROFILE%utton-flash-log.csv (on this PC only, never in the repo): local time, the button's node ID
# (as the page shows it), its MAC, the port, the firmware (git describe at build, "-dirty" included), the start
# of the ELF hash (as the page and a core dump show it), and which upload it was. A failed write isn't logged.
Import("env")  # noqa: F821  (provided by PlatformIO)

import csv
import datetime
import hashlib
import os
import re
import subprocess
import time

FLASH_LOG = os.path.join(os.path.expanduser("~"), "button-flash-log.csv")
FLASH_LOG_FIELDS = ["time", "node", "mac", "port", "firmware", "elf", "how"]


def node_id(mac):
    # The node ID is the low 16 bits of the BLE address, which is the base MAC (the USB serial number) + 2.
    try:
        return "%04X" % ((int(mac.replace(":", ""), 16) + 2) & 0xFFFF)
    except ValueError:
        return ""


def build_info(env):
    build = env.subst("$BUILD_DIR")
    ver = ""
    stamp = os.path.join(build, "fw_version.txt")  # (build_version.py: git describe when it was built)
    if os.path.isfile(stamp):
        ver = open(stamp).read().strip()
    elf = ""
    path = env.subst("$BUILD_DIR/${PROGNAME}.elf")
    if os.path.isfile(path):
        with open(path, "rb") as f:
            elf = hashlib.sha256(f.read()).hexdigest()[:10]
    return ver, elf


def mac_of(port):
    # The board resets after the write and its port may drop for a moment: look for a few seconds.
    from serial.tools import list_ports

    for _ in range(15):
        for p in list_ports.comports():
            if p.device == port and p.serial_number:
                return p.serial_number
        time.sleep(0.2)
    return ""


def log_flash(env, port, mac, how):
    ver, elf = build_info(env)
    row = {"time": datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"), "node": node_id(mac) if mac else "",
           "mac": mac, "port": port, "firmware": ver, "elf": elf, "how": how}
    try:
        new = not os.path.isfile(FLASH_LOG)
        with open(FLASH_LOG, "a", newline="") as f:
            w = csv.DictWriter(f, fieldnames=FLASH_LOG_FIELDS)
            if new:
                w.writeheader()
            w.writerow(row)
        print("Flash log: %s %s %s elf:%s" % (row["node"] or port, row["port"], ver, elf))
    except OSError as e:
        print("Flash log: not written (%s)" % e)


def after_upload(source, target, env):
    port = env.subst("$UPLOAD_PORT")
    log_flash(env, port, mac_of(port), "upload")

ESPRESSIF_VID = 0x303A
WAIT_S = 30.0  # after the last upload, how long to wait for another board to appear


def ports(min_com):
    from serial.tools import list_ports

    out = []
    for p in list_ports.comports():
        m = re.fullmatch(r"COM(\d+)", p.device or "")
        if m and int(m.group(1)) > min_com and p.vid == ESPRESSIF_VID:
            out.append((int(m.group(1)), p))
    return [p for _, p in sorted(out, key=lambda x: x[0])]


def key_pressed():
    # A key in the terminal (Windows console, which VS Code's task terminal is). Elsewhere: never.
    try:
        import msvcrt
    except ImportError:
        return False
    hit = False
    while msvcrt.kbhit():
        msvcrt.getwch()
        hit = True
    return hit


def upload_all(source, target, env):
    min_com = int(env.GetProjectOption("custom_upload_all_min", "12"))
    dry = os.environ.get("UPLOAD_ALL_DRY") == "1"
    key = lambda p: p.serial_number or p.device
    done, ok, failed, gone = set(), [], [], []
    print("Upload All: Espressif ports above COM%d (plug more in as it goes)" % min_com)
    while True:
        todo = [p for p in ports(min_com) if key(p) not in done]
        if not todo:
            # Nothing left: give a board being plugged in a moment to appear (a key ends the wait).
            print("\nWaiting %d s for another board (press any key to finish now)..." % WAIT_S, flush=True)
            key_pressed()  # (keys pressed during the uploads don't count)
            t = time.time() + WAIT_S
            while not todo and time.time() < t:
                time.sleep(0.2)
                if key_pressed():
                    break
                todo = [p for p in ports(min_com) if key(p) not in done]
            if not todo:
                break
        p = todo[0]
        done.add(key(p))
        name = "%s (%s)" % (p.device, p.serial_number)
        if not any(key(q) == key(p) for q in ports(min_com)):
            print("\n=== %s: gone, skipped ===" % name)
            gone.append(name)
            continue
        e = env.Clone()
        e.Replace(UPLOAD_PORT=p.device)
        cmd = e.subst("$UPLOADCMD", source=source, target=target)
        print("\n=== %s ===\n%s" % (name, cmd))
        if dry:
            ok.append(name)
            continue
        if subprocess.call(cmd, shell=True) == 0:
            ok.append(name)
            log_flash(e, p.device, p.serial_number or "", "upload_all")
        elif not any(key(q) == key(p) for q in ports(min_com)):
            gone.append(name + ", unplugged during the upload")
        else:
            failed.append(name)
    print("\nUpload All%s:" % (" (dry run, nothing written)" if dry else ""))
    print("  written: %s" % (", ".join(ok) or "none"))
    if gone:
        print("  gone:    %s" % ", ".join(gone))
    if failed:
        print("  FAILED:  %s" % ", ".join(failed))
    return 1 if failed else 0


# The app, and the bootloader and partition table the upload command also writes (so a clean build works).
deps = ["$BUILD_DIR/${PROGNAME}.bin"] + [img for _, img in env.get("FLASH_EXTRA_IMAGES", [])]  # noqa: F821

env.AddPostAction("upload", after_upload)  # noqa: F821  (only after a write that succeeded)

env.AddCustomTarget(  # noqa: F821
    name="upload_all",
    dependencies=deps,
    actions=upload_all,
    title="Upload All",
    description="Build once, then upload to every Espressif port above COM12, including ones plugged in as it goes",
)
