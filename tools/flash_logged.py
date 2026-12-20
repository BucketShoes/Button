"""Runs one esptool write (the upload command), shows its output as it comes, and logs the attempt.

    python tools/flash_logged.py <how> <build dir> -- <the esptool command ...>

tools/upload_all.py puts this in front of the upload command, so the normal Upload and Upload All both go through
it. Every attempt, written or not, adds a line to %USERPROFILE%\\button\\flash-log.csv (on this PC only, never in
the repo):

    time      local date and time of the attempt
    node      the button's node ID as the page shows it (the BLE address's low 16 bits: the MAC + 2)
    mac       as esptool read it from the chip (or the port's USB serial number, if esptool never got that far)
    port
    firmware  git describe at build time (tools/build_version.py): the commit hash, "-dirty" with uncommitted
              changes, never a tag
    elf       the start of the ELF hash, as the page and a core dump show it
    how       upload or upload_all
    result    ok, or FAILED (exit code)
    detail    what was written: each image and whether it completed, where a write stopped (its last progress),
              whether the data was verified, and esptool's error
    output    for a failed attempt, the file holding esptool's whole output (%USERPROFILE%\\button\\flash-failures)

The exit code is esptool's, so a failure still fails the upload.
"""
import csv
import datetime
import hashlib
import os
import re
import subprocess
import sys
import time

LOG = os.path.join(os.path.expanduser("~"), "button", "flash-log.csv")
FAIL_DIR = os.path.join(os.path.expanduser("~"), "button", "flash-failures")
FIELDS = ["time", "node", "mac", "port", "firmware", "elf", "how", "result", "detail", "output"]


def node_id(mac):
    try:
        return "%04X" % ((int(mac.replace(":", "").replace("-", ""), 16) + 2) & 0xFFFF)
    except ValueError:
        return ""


def build_info(build):
    ver = elf = ""
    stamp = os.path.join(build, "fw_version.txt")
    if os.path.isfile(stamp):
        ver = open(stamp).read().strip()
    path = os.path.join(build, "firmware.elf")
    if os.path.isfile(path):
        with open(path, "rb") as f:
            elf = hashlib.sha256(f.read()).hexdigest()[:10]
    return ver, elf


def port_serial(port):
    try:
        from serial.tools import list_ports

        for p in list_ports.comports():
            if p.device == port:
                return p.serial_number or ""
    except Exception:
        pass
    return ""


def images(cmd):
    # The offset/file pairs after write-flash (write_flash in older esptool).
    out, i = [], 0
    while i < len(cmd):
        if re.fullmatch(r"0x[0-9a-fA-F]+", cmd[i]) and i + 1 < len(cmd):
            out.append((int(cmd[i], 16), os.path.basename(cmd[i + 1])))
            i += 2
        else:
            i += 1
    return out


def summary(text, cmd, code):
    """What the output says happened: images written, where a write stopped, verification, the error."""
    names = dict(images(cmd))
    wrote = [int(a, 16) for a in re.findall(r"Wrote \d+ bytes.*? at (0x[0-9a-fA-F]+)", text)]
    verified = len(re.findall(r"Hash of data verified", text))
    parts = []
    for off, name in sorted(names.items()):
        if off in wrote:
            parts.append("%s@0x%x written" % (name, off))
    # The write in progress when it stopped: the last progress line past the last completed image.
    prog = re.findall(r"Writing at (0x[0-9a-fA-F]+)[^\n\r%]*?([\d.]+) ?%", text)
    started = re.findall(r"(?:Flash will be erased|Compressed \d+ bytes|Erasing flash)", text)
    if code != 0 and prog:
        at, pct = prog[-1]
        at = int(at, 16)
        region = max((o for o in names if o <= at), default=None)
        if region is not None and region not in wrote:
            parts.append("%s@0x%x STOPPED at %s %% (0x%x): PARTLY WRITTEN" % (names[region], region, pct, at))
    for off, name in sorted(names.items()):
        if off not in wrote and not any(name in p for p in parts):
            parts.append("%s@0x%x not written" % (name, off))
    if not wrote and not prog:
        parts = ["nothing written" + (" (erase may have started)" if started else "")]
    if verified:
        parts.append("verified %d/%d" % (verified, len(names)))
    err = re.findall(r"(A fatal error occurred:[^\r\n]*|Fatal error[^\r\n]*|[A-Za-z.]*(?:Exception|Error): [^\r\n]*)", text)
    if err:
        parts.append(err[-1].strip())
    elif code != 0:
        last = [l.strip() for l in re.split(r"[\r\n]+", text) if l.strip()]
        if last:
            parts.append("last output: " + last[-1][:200])
    return "; ".join(parts)


def main():
    how, build = sys.argv[1], sys.argv[2]
    cmd = sys.argv[sys.argv.index("--") + 1:]
    port = ""
    if "--port" in cmd and cmd.index("--port") + 1 < len(cmd):
        port = cmd[cmd.index("--port") + 1].strip('"')
    serial_before = port_serial(port)
    when = datetime.datetime.now()
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    buf = bytearray()
    try:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        while True:
            b = p.stdout.read1(4096) if hasattr(p.stdout, "read1") else p.stdout.read(1)
            if not b:
                break
            buf += b
            sys.stdout.buffer.write(b)
            sys.stdout.buffer.flush()
        code = p.wait()
    except OSError as e:
        buf += ("could not run the uploader: %s" % e).encode()
        code = 127
    text = buf.decode("utf-8", "replace")
    # esptool 5 prints, on connecting to a C6, "MAC:" with the 8-byte EUI-64 and then "BASE MAC:" with the MAC:
    # the base MAC first, else a "MAC:" line of exactly 6 bytes (older esptool, or chips without an EUI-64).
    m = re.search(r"BASE MAC:\s*([0-9a-fA-F]{2}(?::[0-9a-fA-F]{2}){5})\b", text) or \
        re.search(r"(?<![A-Z_ ])MAC:\s*([0-9a-fA-F]{2}(?::[0-9a-fA-F]{2}){5})(?![:0-9a-fA-F])", text)
    mac = m.group(1).upper() if m else serial_before
    ver, elf = build_info(build)
    detail = summary(text, cmd, code)
    out_file = ""
    if code != 0:
        try:
            os.makedirs(FAIL_DIR, exist_ok=True)
            stem = os.path.join(FAIL_DIR, "%s_%s" % (when.strftime("%Y-%m-%d_%H%M%S"), node_id(mac) if mac else (port or "unknown")))
            out_file, k = stem + ".txt", 1
            while os.path.exists(out_file):  # (two failures in one second)
                k += 1
                out_file = "%s_%d.txt" % (stem, k)
            with open(out_file, "w", encoding="utf-8") as f:
                f.write(" ".join(cmd) + "\n\n" + text)
        except OSError:
            out_file = ""
    row = {"time": when.strftime("%Y-%m-%d %H:%M:%S"), "node": node_id(mac) if mac else "", "mac": mac,
           "port": port, "firmware": ver, "elf": elf, "how": how,
           "result": "ok" if code == 0 else "FAILED (exit %d)" % code, "detail": detail, "output": out_file}
    try:
        os.makedirs(os.path.dirname(LOG), exist_ok=True)
        new = not os.path.isfile(LOG)
        with open(LOG, "a", newline="", encoding="utf-8") as f:
            w = csv.DictWriter(f, fieldnames=FIELDS)
            if new:
                w.writeheader()
            w.writerow(row)
        print("\nFlash log: %s %s %s: %s" % (row["node"] or port, row["result"], ver, detail), flush=True)
    except OSError as e:
        print("\nFlash log: not written (%s)" % e, flush=True)
    return code


if __name__ == "__main__":
    sys.exit(main())
