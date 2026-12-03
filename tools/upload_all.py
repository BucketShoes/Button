# PlatformIO extra script: an "Upload All" target that builds once and writes the same firmware to
# every connected button, one after the other.
#
# Which ports: Espressif USB (VID 0x303A, the C6's own USB Serial/JTAG) numbered above COM12
# (custom_upload_all_min in platformio.ini), so lower-numbered ports and other USB serial
# devices are never touched. It lists them before writing anything.
#
#   pio run -e button -t upload_all            (or Project Tasks > Custom > Upload All in VS Code)
#   set UPLOAD_ALL_DRY=1 first to only print the ports and the command
#
# Each board gets exactly what the normal Upload writes (bootloader, partition table, app, and the
# audio partition per custom_audio, see audio_flash.py).
Import("env")  # noqa: F821  (provided by PlatformIO)

import os
import re
import subprocess

ESPRESSIF_VID = 0x303A


def ports(min_com):
    from serial.tools import list_ports

    out = []
    for p in list_ports.comports():
        m = re.fullmatch(r"COM(\d+)", p.device or "")
        if m and int(m.group(1)) > min_com and p.vid == ESPRESSIF_VID:
            out.append((int(m.group(1)), p))
    return [p for _, p in sorted(out, key=lambda x: x[0])]


def upload_all(source, target, env):
    min_com = int(env.GetProjectOption("custom_upload_all_min", "12"))
    found = ports(min_com)
    if not found:
        print("Upload All: no Espressif ports above COM%d" % min_com)
        return 1
    print("Upload All: %d port(s) above COM%d:" % (len(found), min_com))
    for p in found:
        print("  %s  %s  (serial %s)" % (p.device, p.description, p.serial_number))
    dry = os.environ.get("UPLOAD_ALL_DRY") == "1"
    failed = []
    for p in found:
        e = env.Clone()
        e.Replace(UPLOAD_PORT=p.device)
        cmd = e.subst("$UPLOADCMD", source=source, target=target)
        print("\n=== %s ===\n%s" % (p.device, cmd))
        if dry:
            continue
        if subprocess.call(cmd, shell=True) != 0:
            failed.append(p.device)
    if dry:
        print("\nUpload All: dry run, nothing written")
        return 0
    ok = [p.device for p in found if p.device not in failed]
    print("\nUpload All: written to %s%s" % (", ".join(ok) or "none", "; FAILED: " + ", ".join(failed) if failed else ""))
    return 1 if failed else 0


# The app, and the bootloader and partition table the upload command also writes (so a clean build works).
deps = ["$BUILD_DIR/${PROGNAME}.bin"] + [img for _, img in env.get("FLASH_EXTRA_IMAGES", [])]  # noqa: F821

env.AddCustomTarget(  # noqa: F821
    name="upload_all",
    dependencies=deps,
    actions=upload_all,
    title="Upload All",
    description="Build once, then upload to every Espressif port above COM12",
)
