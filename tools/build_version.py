# PlatformIO pre-script: keeps the app's build info (esp_app_desc_t: version, date, time) current.
#
# The version (CMakeLists.txt: "g" + git describe --always --dirty --abbrev=10 --exclude=*, the commit
# hash and "-dirty", never a tag) is taken when CMake configures, and the
# PlatformIO builder only reconfigures when sdkconfig or a CMakeLists.txt changes. So without this
# the version and build time stayed at the first configure (8bd3d3b-dirty, Nov 23) on every build,
# and the boot log and the image looked like old firmware. When that has changed since the
# last configure, the CMake cache is removed: the builder reconfigures, and only esp_app_desc.c is
# recompiled (its version define changed), with a fresh date and time. The same tree still builds
# to the same ELF.
Import("env")  # noqa: F821  (provided by PlatformIO)

import os
import subprocess

project = env.subst("$PROJECT_DIR")  # noqa: F821
build = env.subst("$BUILD_DIR")  # noqa: F821
try:
    ver = subprocess.run(["git", "describe", "--always", "--dirty", "--abbrev=10", "--exclude=*"], cwd=project,
                         capture_output=True, text=True, check=True).stdout.strip()
except Exception as e:  # no git: leave the build alone
    print("build_version: git describe failed (%s), build info not refreshed" % e)
    ver = None

if ver:
    stamp = os.path.join(build, "fw_version.txt")
    old = open(stamp).read().strip() if os.path.isfile(stamp) else None
    if old != ver:
        cache = os.path.join(build, "CMakeCache.txt")
        if os.path.isfile(cache):
            os.remove(cache)
        os.makedirs(build, exist_ok=True)
        with open(stamp, "w") as f:
            f.write(ver + "\n")
        print("build_version: %s -> %s, reconfiguring for the build info" % (old, ver))
