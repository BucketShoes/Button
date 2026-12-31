# PlatformIO extra script, for every env: the BLE update loader and the files the update page takes (design/update.md).
#
# - Builds the loader for this board (loader/, a project of its own) when anything it's made from has changed, and adds
#   it to what Upload and Upload All write, at the partition table's "loader" offset.
# - Writes otadata as "start the app" in place of PlatformIO's blank ota_data_initial.bin, which would start the loader.
# - After each firmware build, copies the image to update-files/button-<board>-<version>.bin, for docs/update.html,
#   and removes that board's older ones. The loader's too, as loader-<board>-<version>.bin: the app can write that one.
#
# Before tools/upload_all.py in extra_scripts (that reads the list of images to write).
Import("env")  # noqa: F821  (provided by PlatformIO)

import binascii
import glob
import os
import re
import shutil
import struct
import subprocess
import sys

project = env.subst("$PROJECT_DIR")  # noqa: F821
build = env.subst("$BUILD_DIR")  # noqa: F821
board = re.search(r"-DBOARD=(\w+)", env.GetProjectOption("board_build.cmake_extra_args")).group(1)  # noqa: F821
UPDATE_DESC = 24 + 8 + 256  # src/update_desc.h


def partitions():
    out = {}
    with open(os.path.join(project, env.GetProjectOption("board_build.partitions"))) as f:  # noqa: F821
        for line in f:
            p = [x.strip() for x in line.split("#")[0].split(",")]
            if len(p) >= 5:
                out[p[0]] = (int(p[3], 0), int(p[4], 0))
    return out


parts = partitions()

# ---- the loader
ldr_dir = os.path.join(project, "loader")
ldr_bin = os.path.join(build, "loader.bin")
SHARED = ("board.h", "board.c", "sense.h", "sense.c", "display.h", "display.c", "lz.h", "lz.c", "update_desc.h", "gatt_table.h", "Kconfig.projbuild")
ldr_sources = sorted(
    [p for p in glob.glob(os.path.join(ldr_dir, "src", "*")) if os.path.isfile(p)]
    + [os.path.join(ldr_dir, f) for f in ("CMakeLists.txt", "platformio.ini", "sdkconfig.defaults")]
    + [os.path.join(project, "src", f) for f in SHARED]
    + [os.path.join(project, "boards", board + ".defaults")]
)


def git(*args):
    try:
        return subprocess.run(["git", *args, "--", "loader"] + ["src/" + f for f in SHARED], cwd=project,
                              capture_output=True, text=True, check=True).stdout.strip()
    except Exception:  # no git: built when its files change
        return ""


# As loader/CMakeLists.txt makes its version: a commit of the same files builds it again, without "-dirty".
ldr_version = git("log", "-1", "--format=%h", "--abbrev=10") + ("-dirty" if git("status", "--porcelain") else "")


def build_loader(source, target, env):
    print("Building the update loader for %s" % board, flush=True)
    out = os.path.join(project, ".pio", "ldr")  # (short: Windows' path length limit)
    # Made again from the defaults, and configured again for its version.
    for f in (os.path.join(ldr_dir, "sdkconfig." + board), os.path.join(out, board, "CMakeCache.txt")):
        if os.path.isfile(f):
            os.remove(f)
    e = {k: v for k, v in os.environ.items() if not k.startswith(("IDF_", "ESP_IDF", "PLATFORMIO_"))}
    if os.environ.get("PLATFORMIO_CORE_DIR"):
        e["PLATFORMIO_CORE_DIR"] = os.environ["PLATFORMIO_CORE_DIR"]
    e["PLATFORMIO_BUILD_DIR"] = out
    r = subprocess.run([sys.executable, "-m", "platformio", "run", "-d", ldr_dir, "-e", board], env=e)
    if r.returncode:
        print("The update loader didn't build")
        return r.returncode
    img = os.path.join(out, board, "firmware.bin")
    size, room = os.path.getsize(img), parts["loader"][1]
    print("Update loader: %d bytes of %d (%d %%)" % (size, room, size * 100 // room))
    if size > room:
        print("The update loader is larger than its partition")
        return 1
    with open(img, "rb") as f:
        header = f.read(4)
    flash = 1 << (header[3] >> 4)  # (MB: esp_image_header_t, spi_size)
    want = int(env.GetProjectOption("board_build.flash_size").rstrip("MB"))
    if flash != want:
        print("The update loader's image is for %d MB of flash, and this board has %d: it wouldn't start" % (flash, want))
        return 1
    shutil.copyfile(img, str(target[0]))
    return 0


loader = env.Command(ldr_bin, ldr_sources + [env.Value(ldr_version)], env.VerboseAction(build_loader, "Update loader"))  # noqa: F821
env.Depends("$BUILD_DIR/${PROGNAME}.bin", loader)  # noqa: F821
image = (hex(parts["loader"][0]), ldr_bin)
env.Append(FLASH_EXTRA_IMAGES=[image], UPLOADERFLAGS=list(image))  # noqa: F821

# ---- otadata: sequence 1 (the first app slot), state valid (2: not on trial)
seq = struct.pack("<I", 1)
entry = seq + b"\xff" * 20 + struct.pack("<II", 2, binascii.crc32(seq, 0xFFFFFFFF))
os.makedirs(build, exist_ok=True)
ota_bin = os.path.join(build, "otadata_app.bin")  # (PlatformIO makes its blank one again in every build)
with open(ota_bin, "wb") as f:
    f.write(entry.ljust(parts["otadata"][1], b"\xff"))


def is_blank(p):
    return os.path.basename(str(p)) == "ota_data_initial.bin"


extra = [(o, ota_bin if is_blank(p) else p) for o, p in env.get("FLASH_EXTRA_IMAGES", [])]  # noqa: F821
flags = [ota_bin if is_blank(p) else p for p in env.get("UPLOADERFLAGS", [])]  # noqa: F821
if ota_bin not in [p for _, p in extra] or ota_bin not in flags:
    raise SystemExit("tools/loader.py: PlatformIO's otadata image isn't where it was, so Upload would start the loader")
env.Replace(FLASH_EXTRA_IMAGES=extra, UPLOADERFLAGS=flags)  # noqa: F821


# ---- the file for the update page
def update_file(source, target, env):
    img = env.subst("$BUILD_DIR/${PROGNAME}.bin")
    with open(img, "rb") as f:
        head = f.read(UPDATE_DESC + 32)
    magic, name = struct.unpack_from("<8s24s", head, UPDATE_DESC)
    name = name.split(b"\0")[0].decode("ascii", "replace")
    if magic != b"CAPTBTN\0" or name != board:
        print("Update file: the image doesn't say it's for %s (src/update.c), not made" % board)
        return 1
    version = head[24 + 8 + 16:24 + 8 + 48].split(b"\0")[0].decode("ascii", "replace")
    out = os.path.join(project, "update-files")
    os.makedirs(out, exist_ok=True)
    new = os.path.join(out, "button-%s-%s.bin" % (board, version))
    for old in glob.glob(os.path.join(out, "button-%s-*.bin" % board)):
        if old != new:
            os.remove(old)
    shutil.copyfile(img, new)
    print("Update file for the page: %s" % os.path.relpath(new, project))
    with open(ldr_bin, "rb") as f:
        head = f.read(UPDATE_DESC + 32)
    if head[UPDATE_DESC:UPDATE_DESC + 8] != b"CAPTLDR\0":
        print("Loader file: the image doesn't say what it is (loader/src/main.c, LOADER_DESC), not made")
        return 1
    new = os.path.join(out, "loader-%s-%s.bin" % (board, head[48:80].split(b"\0")[0].decode("ascii", "replace")))
    for old in glob.glob(os.path.join(out, "loader-%s-*.bin" % board)):
        if old != new:
            os.remove(old)
    shutil.copyfile(ldr_bin, new)
    return 0


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", update_file)  # noqa: F821
