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
# The flash log: the upload command (the normal Upload's and each of Upload All's) runs through
# tools/flash_logged.py, which logs every attempt, written or failed, with what was written, to
# %USERPROFILE%\button\flash-log.csv (see there).
Import("env")  # noqa: F821  (provided by PlatformIO)

import os
import re
import subprocess
import time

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
        e.Replace(UPLOAD_PORT=p.device, UPLOAD_HOW="upload_all")
        cmd = e.subst("$UPLOADCMD", source=source, target=target)
        print("\n=== %s ===\n%s" % (name, cmd))
        if dry:
            ok.append(name)
            continue
        if subprocess.call(cmd, shell=True) == 0:
            ok.append(name)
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

# Every upload through the flash log (the command and its exit code are esptool's).
env.Replace(  # noqa: F821
    UPLOAD_HOW="upload",
    UPLOADCMD='"$PYTHONEXE" "%s" $UPLOAD_HOW "$BUILD_DIR" -- ' % os.path.join(env.subst("$PROJECT_DIR"), "tools", "flash_logged.py")  # noqa: F821
    + env.get("UPLOADCMD", ""),  # noqa: F821
)

# Upload All only in env:button: it writes to every Espressif port above COM12, and a XIAO or a DevKit's native
# USB port is one too, so another board's env would write its image over the buttons.
if env.subst("$PIOENV") == "button":  # noqa: F821
    env.AddCustomTarget(  # noqa: F821
        name="upload_all",
        dependencies=deps,
        actions=upload_all,
        title="Upload All",
        description="Build once, then upload to every Espressif port above COM12, including ones plugged in as it goes",
    )
