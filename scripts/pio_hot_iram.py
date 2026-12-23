"""
PlatformIO: run the functions listed in hot_functions.txt from internal RAM.

LVGL is not patched. The installed core's linker script is copied into the build
folder with the listed functions added to the internal-RAM section; the copy is
found first because its folder comes first in the library path. It is made again
for every build, so it follows the installed core. After linking, the addresses
are checked: a function the compiler renamed or inlined stops the build.
"""
import re
import subprocess
from pathlib import Path

Import("env")

IRAM = range(0x40370000, 0x403E0000)
ANCHOR = "    *(.iram1 .iram1.*)\n"
LIST = Path(env.subst("$PROJECT_DIR")) / "scripts" / "hot_functions.txt"


def fail(message):
    print("\nhot functions: " + message + "\n")
    env.Exit(1)


def read_list():
    names = []
    for line in LIST.read_text(encoding="utf-8").splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            source, _, name = line.rpartition(":")
            names.append((source, name))
    return names


def patterns(source, name):
    where = "*" + source + ".o" if source else "*"
    # GCC writes $ or . before isra, part, constprop
    return "    %s(.literal.%s .text.%s)\n" % (where, name, name) + "".join(
        "    %s(.literal.%s%s* .text.%s%s*)\n" % (where, name, s, name, s)
        for s in ("?isra", "?part", "?constprop"))


hot = read_list()
framework = Path(env.PioPlatform().get_package_dir("framework-arduinoespressif32"))
memory_type = env.BoardConfig().get("build.arduino.memory_type", "qio_opi")
script = (framework / "tools/sdk/esp32s3" / memory_type / "sections.ld").read_text(encoding="utf-8")
if script.count(ANCHOR) != 1:
    fail("the core's sections.ld has changed: no place found to insert them")
out = Path(env.subst("$BUILD_DIR")) / "ld"
out.mkdir(parents=True, exist_ok=True)
text = script.replace(ANCHOR, ANCHOR + "".join(patterns(*h) for h in hot))
target = out / "sections.ld"
if not target.exists() or target.read_text(encoding="utf-8") != text:
    target.write_text(text, encoding="utf-8")
    for elf in out.parent.glob("*.elf"):    # SCons does not know the script: link again
        elf.unlink()
env.Prepend(LIBPATH=[str(out)])


def check(target, source, env):
    nm = env.subst("$CC").replace("-gcc", "-nm")
    lines = subprocess.run([nm, "-S", str(target[0])], env=env["ENV"], check=True, capture_output=True, text=True).stdout
    found = {}
    for m in re.finditer(r"^(\w+) (\w+) [tT] (\S+)$", lines, re.M):
        if int(m[1], 16) in IRAM:
            name = re.split(r"[$.](?:isra|part|constprop)", m[3])[0]
            found[name] = found.get(name, 0) + int(m[2], 16)
    missing = [n for _, n in hot if n not in found]
    if missing:
        Path(str(target[0])).unlink()
        fail("not in internal RAM (renamed or inlined?): " + ", ".join(missing))
    total = sum(found[n] for _, n in hot)
    print("hot functions: %d in internal RAM, %d bytes" % (len(hot), total))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.elf", check)
