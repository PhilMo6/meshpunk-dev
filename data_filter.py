# data_filter.py — one data/ tree, per-board shipping filter.
#
# Every board builds from the same data/ tree, but not every file belongs on
# every board: ELF module artifacts are per CPU architecture — the Xtensa
# boards' "<x>.elf" files and the RISC-V (T-Display P4) "<x>.rv32.elf"
# files sit side by side (docs/DEVICE_EXPANSION_PLAN_2026-09-08.md 3.1).
# ships(rel_path, arch, board) is the single rule set,
# source_path(rel_path, full_path, overlay) the file a kept file ships from
# (the generations paragraph below) and shipped_bytes(rel_path, full_path,
# arch) the content it ships with; three consumers apply them:
#
#  * make_data_pack.py (the release envs' embedded first-boot pack) skips
#    the files the board does not ship and packs shipped_bytes();
#  * this file as an extra_script (pre:) for the buildfs/uploadfs targets:
#    stage() copies the kept files into $BUILD_DIR/data_filtered and points
#    the filesystem-image builder (PROJECT_DATA_DIR) at that copy, so the
#    image on the device carries only the board's files. Firmware builds are
#    not touched;
#  * merge_bin.py builds the Launcher payload image from stage()'s copy.
#
# A ".version" marker ships with a "target=<arch>" line added: the App
# Library takes a marker without one as another target's build whenever the
# catalog entry lists files for this target (App Library build_missing).
# The markers in data/ carry no target line: one tree serves every board.
#
# Arch comes from the board's MCU (board_build / board JSON "build.mcu"):
# esp32s3 -> "xtensa", esp32p4 -> "rv32". Software for hardware that only
# some boards have ships on those boards alone (BOARD_ONLY; board name =
# platformio.ini `board`): every other board gets it from the App Library.
# Board-specific skips go into BOARD_SKIP, empty today.
#
# Two firmware generations run on the Xtensa boards: the root envs' Arduino 2
# firmware (ESP-IDF 4.4) and the s3/ project's ESP-IDF 5 firmware (framework
# espidf). Each loads only Xtensa modules of its own generation, the byte
# e_ident[EI_ABIVERSION] (lib/elf_loader/elf_loader.c: 0 = Arduino 2, 5 =
# ESP-IDF 5). data/ keeps the Arduino 2 builds; an ESP-IDF 5 Xtensa build
# ships every Xtensa module file of data/ from its project's data_overlay/
# at the same path instead (each module's build.ps1 -Arch s3idf5 stages its
# builds there). An overlay file that is missing or of another generation,
# and an overlay file with no data/ counterpart, stop the build
# (module_overlay, source_path, check_overlay).

import fnmatch
import os
import shutil

# Files that exist for one architecture only. A file matches the first rule
# whose pattern fits (fnmatch on the forward-slash path relative to data/,
# with a leading '/'); files that match no rule ship everywhere.
ARCH_RULES = [
    ("*.rv32.elf",      {"rv32"}),
    ("*.app.elf",       {"xtensa"}),
    ("*.loraproto.elf", {"xtensa"}),
    ("*.bleproto.elf",  {"xtensa"}),
    ("*.drv.elf",       {"xtensa"}),
    ("*.plugin.elf",    {"xtensa"}),
    ("*.camcodec.elf",  {"xtensa"}),
]

# Files that only the named boards ship (same matching; a file takes the
# first rule whose pattern fits, and ARCH_RULES still applies to it). The
# T-Display P4 (board "esp32-p4") has a camera: its image carries the Camera
# and QR Scanner apps and the webcam driver. The other boards have none and
# install the three from the App Library.
BOARD_ONLY = [
    ("/lua/apps/Tools/Camera/*",     {"esp32-p4"}),
    ("/lua/apps/Tools/QR Scanner/*", {"esp32-p4"}),
    ("/usb_drivers/uvc/*",           {"esp32-p4"}),
]

# Per-board skips: board name -> list of patterns (same matching) that board
# never ships. Empty.
BOARD_SKIP = {}

MCU_ARCH = {
    "esp32":   "xtensa",
    "esp32s2": "xtensa",
    "esp32s3": "xtensa",
    "esp32p4": "rv32",
    "esp32c3": "rv32",
    "esp32c6": "rv32",
}

FS_TARGETS = {"buildfs", "uploadfs", "uploadfsota"}

MARKER_NAME = ".version"

# The ESP-IDF 5 Xtensa builds' module directory inside their project, and the
# generation byte their modules carry (modules/module_abi.ps1 writes it).
OVERLAY_DIR_NAME = "data_overlay"
EI_ABIVERSION = 8
XTENSA_ABI_IDF5 = 5


def arch_of(mcu):
    """CPU architecture name for a board JSON "build.mcu" value."""
    return MCU_ARCH.get(str(mcu).lower(), "xtensa")


def module_overlay(project_dir, frameworks, arch):
    """The directory an ESP-IDF 5 Xtensa build ships its Xtensa module files
    from (project_dir/data_overlay), or None: every other build ships them
    from data/. `frameworks` is the env's PIOFRAMEWORK."""
    if arch != "xtensa" or "espidf" not in frameworks:
        return None
    overlay = os.path.join(project_dir, OVERLAY_DIR_NAME)
    if not os.path.isdir(overlay):
        raise RuntimeError("data_filter: an ESP-IDF 5 Xtensa build ships its "
                           "modules from %s, which does not exist" % overlay)
    return overlay


def is_xtensa_module(rel_path):
    """True when data/<rel_path> is an Xtensa-only ELF module (ARCH_RULES)."""
    rel = "/" + rel_path.replace(os.sep, "/").lstrip("/")
    name = rel.rsplit("/", 1)[-1]
    for pattern, archs in ARCH_RULES:
        if fnmatch.fnmatch(rel, pattern) or fnmatch.fnmatch(name, pattern):
            return archs == {"xtensa"}
    return False


def source_path(rel_path, full_path, overlay):
    """The file data/<rel_path> (at full_path) ships from: with an overlay, an
    Xtensa module comes from the overlay's file at the same path, which must
    be an ESP-IDF 5 build; everything else ships from full_path."""
    if overlay is None or not is_xtensa_module(rel_path):
        return full_path
    rel = rel_path.replace(os.sep, "/").lstrip("/")
    src = os.path.join(overlay, rel.replace("/", os.sep))
    if not os.path.isfile(src):
        raise RuntimeError("data_filter: no ESP-IDF 5 build of data/%s in %s "
                           "(the module's build.ps1 -Arch s3idf5 stages it "
                           "there)" % (rel, overlay))
    with open(src, "rb") as f:
        head = f.read(EI_ABIVERSION + 1)
    if (len(head) <= EI_ABIVERSION or head[:4] != b"\x7fELF"
            or head[EI_ABIVERSION] != XTENSA_ABI_IDF5):
        raise RuntimeError("data_filter: %s is not an ESP-IDF 5 module build "
                           "(e_ident[EI_ABIVERSION] must be %d)"
                           % (src, XTENSA_ABI_IDF5))
    return src


def check_overlay(data_dir, overlay):
    """Stops the build on an overlay file with no data/ counterpart: an
    overlay file only replaces the data/ file of the same path."""
    if overlay is None:
        return
    for root, dirs, names in os.walk(overlay):
        for name in names:
            full = os.path.join(root, name)
            rel = os.path.relpath(full, overlay)
            if not os.path.isfile(os.path.join(data_dir, rel)):
                raise RuntimeError("data_filter: %s has no counterpart in %s"
                                   % (full, data_dir))


def ships(rel_path, arch, board=None):
    """True when the board of architecture `arch` carries data/<rel_path>."""
    rel = "/" + rel_path.replace(os.sep, "/").lstrip("/")
    name = rel.rsplit("/", 1)[-1]
    for pattern in BOARD_SKIP.get(board or "", []):
        if fnmatch.fnmatch(rel, pattern) or fnmatch.fnmatch(name, pattern):
            return False
    for pattern, boards in BOARD_ONLY:
        if fnmatch.fnmatch(rel, pattern) or fnmatch.fnmatch(name, pattern):
            if (board or "") not in boards:
                return False
            break
    for pattern, archs in ARCH_RULES:
        if fnmatch.fnmatch(rel, pattern) or fnmatch.fnmatch(name, pattern):
            return arch in archs
    return True


def shipped_bytes(rel_path, full_path, arch):
    """The content the board of architecture `arch` ships for data/<rel_path>.

    A ".version" marker gets "target=<arch>" appended, in the shape
    lib/downloader.lua writes: version, location and category lines, then
    the prefix-tagged lines, joined by "\\n" with no trailing newline. Lines
    1-3 are positional (downloader read_version), so empty lines after them
    at the end are dropped and a shorter marker gets an empty category line
    first. A marker that already has a target line stops the build. Every
    other file ships unchanged.
    """
    with open(full_path, "rb") as f:
        data = f.read()
    if rel_path.replace(os.sep, "/").rsplit("/", 1)[-1] != MARKER_NAME:
        return data
    lines = data.decode("utf-8").replace("\r", "").split("\n")
    if any(ln.startswith("target=") for ln in lines):
        raise RuntimeError("data_filter: data/%s already has a target= line; "
                           "the markers in data/ serve every board"
                           % rel_path.lstrip("/"))
    while len(lines) > 3 and lines[-1] == "":
        lines.pop()
    while len(lines) < 3:
        lines.append("")
    lines.append("target=" + arch)
    return "\n".join(lines).encode("utf-8")


def walk_kept(data_dir, arch, board=None, overlay=None):
    """Yield (rel_path, source path) for every file the board ships, sorted."""
    check_overlay(data_dir, overlay)
    for root, dirs, names in os.walk(data_dir):
        dirs.sort()
        for name in sorted(names):
            full = os.path.join(root, name)
            rel = os.path.relpath(full, data_dir).replace(os.sep, "/")
            if ships(rel, arch, board):
                yield rel, source_path(rel, full, overlay)


def stage(data_dir, out_dir, arch, board=None, overlay=None):
    """Rebuild out_dir as the filtered copy of data_dir, Xtensa modules from
    `overlay` when given (module_overlay); returns (kept, skipped)."""
    check_overlay(data_dir, overlay)
    if os.path.isdir(out_dir):
        shutil.rmtree(out_dir)
    kept = 0
    skipped = []
    for root, dirs, names in os.walk(data_dir):
        dirs.sort()
        for name in sorted(names):
            full = os.path.join(root, name)
            rel = os.path.relpath(full, data_dir).replace(os.sep, "/")
            if not ships(rel, arch, board):
                skipped.append(rel)
                continue
            dst = os.path.join(out_dir, rel.replace("/", os.sep))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if name == MARKER_NAME:
                with open(dst, "wb") as f:
                    f.write(shipped_bytes(rel, full, arch))
            else:
                shutil.copy2(source_path(rel, full, overlay), dst)
            kept += 1
    return kept, skipped


# ── PlatformIO extra_script entry ───────────────────────────────────────────
# Only when run by SCons (Import exists); plain `import data_filter` from
# make_data_pack.py takes the functions above and nothing else.
try:
    Import("env")  # noqa: F821  (SCons global)
    _is_scons = True
except NameError:
    _is_scons = False

if _is_scons:
    from SCons.Script import COMMAND_LINE_TARGETS

    if FS_TARGETS & set(COMMAND_LINE_TARGETS):
        _mcu = env.BoardConfig().get("build.mcu", "")
        _arch = arch_of(_mcu)
        _board = env.get("BOARD", "")
        _src = env.subst("$PROJECT_DATA_DIR")
        _dst = os.path.join(env.subst("$BUILD_DIR"), "data_filtered")
        _overlay = module_overlay(env.subst("$PROJECT_DIR"),
                                  env.get("PIOFRAMEWORK", []), _arch)
        if os.path.isdir(_src):
            _kept, _skipped = stage(_src, _dst, _arch, _board, _overlay)
            env.Replace(PROJECT_DATA_DIR=_dst)
            print("data_filter: %s/%s ships %d files from %s%s; skipped %d: %s"
                  % (_board, _arch, _kept, _src,
                     " (Xtensa modules from %s)" % _overlay if _overlay else "",
                     len(_skipped), ", ".join(_skipped) if _skipped else "-"))
        else:
            print("data_filter: no data directory at %s" % _src)
