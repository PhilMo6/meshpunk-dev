# Build the Pyxel game player (MicroPython + pyxel API) as a loadable ELF
# module for the ESP32-S3, and publish it with its Python library to the Dev
# catalog repo (meshpunk-apps-dev/apps/Pyxel beside this repo; the elf also
# to its module-src mirror). A pylib file new to pylib/ also needs its line
# in the catalog entry's files. The firmware's own copy
# (data/lua/apps/Games/Pyxel) is copied from there by hand when a build is
# wanted in the firmware for testing.
#
# -Arch s3 (default) = the Xtensa artifact pyxel.app.elf for the S3 boards'
# Arduino 2 firmware, unchanged. Not published: the catalog's files hold the
# ESP-IDF 5 build, behind min_fw 17.
# -Arch s3idf5 = idf5/pyxel.app.elf for the S3 boards' ESP-IDF 5 firmware
# (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0), objects in obj-s3idf5/,
# the Xtensa .iram.text flags and audit as for s3, ABI version 5 in
# e_ident[EI_ABIVERSION] (../module_abi.ps1). Published to the app folder
# as pyxel.app.elf, to the module-src mirror at this tree's path.
# -Arch rv32 = pyxel.app.rv32.elf for the T-Display P4 (the gameboy module's
# pattern): the riscv32-esp toolchain, the P4 firmware's ISA and float ABI
# (rv32imafc, ilp32f), -mno-relax, objects in obj-rv32/, and no -lgcc: the
# rv32 libgcc.a is not position-independent, so every builtin comes from
# host_exports[] (src/elf_host.cpp). The loader leaves .iram.text where it
# was loaded on RISC-V (lib/elf_loader/elf_loader.c), so the rv32 build
# drops the Xtensa section flags and the l32r audit. Both publish to the
# same app folder (the catalog's files and files_rv32).
param(
    [ValidateSet("s3", "s3idf5", "rv32")]
    [string]$Arch = "s3"
)

. (Join-Path $PSScriptRoot "..\module_abi.ps1")
$ABI_VERSION = $null      # e_ident[EI_ABIVERSION] to write after the link

if ($Arch -eq "rv32") {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-riscv32-esp\bin"
    $CC = "$toolchain\riscv32-esp-elf-gcc.exe"
    $READELF = "$toolchain\riscv32-esp-elf-readelf.exe"
    $ARCH_CFLAGS = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mno-relax")
    $LIBS = @()
    $OUT = "pyxel.app.rv32.elf"
    $obj_dir = "obj-rv32"
} else {
    if ($Arch -eq "s3idf5") {
        $toolchain = $XTENSA_IDF5_BIN
        $ABI_VERSION = $XTENSA_ABI_IDF5
        $OUT = "idf5\pyxel.app.elf"
        $obj_dir = "obj-s3idf5"
        if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    } else {
        $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp32s3\bin"
        $OUT = "pyxel.app.elf"
        $obj_dir = "obj"
    }
    $CC = "$toolchain\xtensa-esp32s3-elf-gcc.exe"
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
    $OBJDUMP = "$toolchain\xtensa-esp32s3-elf-objdump.exe"
    $ARCH_CFLAGS = @("-mlongcalls")
    $LIBS = @("-lgcc")
}

$MP = "micropython"
$LODEPNG = "..\pico8\fake08-src\libs\lodepng"
$DEST = "..\..\..\meshpunk-apps-dev\apps\Pyxel"
$SRC_MIRROR = "..\..\..\meshpunk-apps-dev\module-src\pyxel"

$CFLAGS = $ARCH_CFLAGS + @(
    "-shared", "-fPIC", "-fno-common",
    "-ffunction-sections", "-fdata-sections",
    "-fno-strict-aliasing",
    "-std=gnu99",
    "-DNDEBUG",
    "-DLODEPNG_NO_COMPILE_ENCODER", "-DLODEPNG_NO_COMPILE_DISK",
    "-DLODEPNG_NO_COMPILE_ANCILLARY_CHUNKS", "-DLODEPNG_NO_COMPILE_CPP",
    "-I$MP", "-Isrc", "-I$LODEPNG",
    "-Wno-unused-variable", "-Wno-unused-but-set-variable"
)

# -z nocombreloc: keeps the R_XTENSA_RTLD relocs where BFD expects them
# (elf32-xtensa.c assert). No libm: math comes from host exports plus
# src/libm_extra.c.
$LDFLAGS = @(
    "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,-e,main",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc"
)

# The interpreter loop, object model and all drawing: -O2. The rest: -Os.
$hot = @(
    "vm.c", "runtime.c", "map.c", "obj.c", "objfun.c", "objtype.c", "objlist.c",
    "objint.c", "objfloat.c", "objdict.c", "gc.c", "qstr.c", "nativeglue.c",
    "bc.c", "argcheck.c", "objmodule.c", "objtuple.c",
    "gfx.c", "display.c", "api.c", "input.c", "audio.c", "sound.c"
)

# Files holding .iram.text functions (MICROPY_WRAP_* and PX_IRAM in
# mpconfigport.h). The section is copied to internal SRAM as a unit, so its
# literal pools must live inside it (-mtext-section-literals), and switch
# tables must not be emitted into it (-fno-jump-tables). Audited after linking.
$iram_files = @(
    "vm.c", "map.c", "runtime.c", "obj.c", "objfun.c", "objtype.c", "objint.c",
    "objfloat.c", "objtuple.c", "objmodule.c", "gc.c", "qstr.c", "bc.c", "argcheck.c"
)

$sources = @()
$sources += Get-ChildItem "$MP\py\*.c" | ForEach-Object { $_.FullName }
$sources += (Get-Item "$MP\shared\runtime\gchelper_generic.c").FullName
$sources += (Get-Item "$MP\extmod\modjson.c").FullName
$sources += Get-ChildItem "src\*.c" | ForEach-Object { $_.FullName }
$sources += (Get-Item "$LODEPNG\lodepng.cpp").FullName

if (-not (Test-Path $obj_dir)) { New-Item -ItemType Directory $obj_dir | Out-Null }

# Any header newer than an object makes that object stale (no per-file deps).
$headers = @()
$headers += Get-ChildItem -Path $MP -Filter *.h -Recurse
$headers += Get-ChildItem -Path "src" -Filter *.h
$newest_header = ($headers | Measure-Object -Property LastWriteTime -Maximum).Maximum

$objects = @()
$failed = $false
foreach ($src in $sources) {
    $name = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $dir = Split-Path (Split-Path $src -Parent) -Leaf
    $obj = "$obj_dir/${dir}_$name.o"
    $objects += $obj
    if ((Test-Path $obj) `
        -and ((Get-Item $src).LastWriteTime -le (Get-Item $obj).LastWriteTime) `
        -and ($newest_header -le (Get-Item $obj).LastWriteTime)) {
        continue
    }
    $srcname = [System.IO.Path]::GetFileName($src)
    $opt = if ($hot -contains $srcname) { "-O2" } else { "-Os" }
    $lang = if ($srcname -eq "lodepng.cpp") { @("-x", "c") } else { @() }
    # src/: no fused multiply-add (madd.s), so float rounding matches upstream's
    # (Rust never contracts) and blit transforms pick the same source pixels.
    $extra = @(if (($iram_files -contains $srcname) -and ($dir -eq "py")) {
        if ($Arch -ne "rv32") { "-mtext-section-literals", "-fno-jump-tables" }
    } elseif ($dir -eq "src") {
        "-ffp-contract=off"
    })
    Write-Host "  CC $srcname ($opt)"
    & $CC $CFLAGS $opt @lang @extra -c -o $obj $src
    if ($LASTEXITCODE -ne 0) {
        Write-Host "  FAILED: $srcname"
        $failed = $true
    }
}

if ($failed) {
    Write-Host "Compilation failed!"
    exit 1
}

Write-Host "Linking..."
& $CC $CFLAGS $LDFLAGS -o $OUT @objects @LIBS
if ($LASTEXITCODE -ne 0) {
    Write-Host "Link failed!"
    exit 1
}
if ($ABI_VERSION -ne $null) { Set-ElfAbiVersion $OUT $ABI_VERSION }

$size = (Get-Item $OUT).Length
Write-Host "Success: $OUT ($([math]::Round($size/1024, 1)) KB)"

# l32r is PC-relative and fixed at link time: every literal an .iram.text
# instruction loads must lie inside the section, or it breaks once moved.
# RISC-V: PX_IRAM puts nothing in the section there (micropython/
# mpconfigport.h defines it for __xtensa__ only), so there is nothing to
# audit.
$iram = & $READELF -S -W $OUT | Select-String '\.iram\.text\s+PROGBITS\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)'
Write-Host ""
if ($Arch -eq "rv32") {
    Write-Host ".iram.text: none on rv32 (PX_IRAM is Xtensa-only)"
} else {
    if (-not $iram) {
        Write-Host "No .iram.text section!"
        exit 1
    }
    $sec_addr = [Convert]::ToUInt32($iram.Matches[0].Groups[1].Value, 16)
    $sec_size = [Convert]::ToUInt32($iram.Matches[0].Groups[2].Value, 16)
    $sec_end = $sec_addr + $sec_size
    Write-Host ".iram.text: $sec_size bytes of internal SRAM at load"
    $escapes = 0
    $literals = 0
    foreach ($line in (& $OBJDUMP -d --section=.iram.text $OUT)) {
        if ($line -match 'l32r\s+a\d+,\s*(?:0x)?([0-9a-fA-F]+)') {
            $literals++
            $t = [Convert]::ToUInt32($matches[1], 16)
            if ($t -lt $sec_addr -or $t -ge $sec_end) {
                if ($escapes -lt 5) { Write-Host "  ESCAPES SECTION: $($line.Trim())" }
                $escapes++
            }
        }
    }
    if ($escapes -gt 0) {
        Write-Host "  $escapes of $literals l32r targets fall outside .iram.text."
        exit 1
    }
    Write-Host "  all $literals l32r targets resolve inside the section"
}

# Every UND symbol must be in host_exports[] (src/elf_host.cpp) or the module
# fails to load: checked against the table itself, and fatal here.
$exports = @{}
Select-String -Path "..\..\src\elf_host.cpp" -Pattern '\{\s*"([A-Za-z_0-9]+)"' -AllMatches | ForEach-Object {
    foreach ($m in $_.Matches) { $exports[$m.Groups[1].Value] = $true }
}
# host_exports[]' U32_MANGLED entries, spelled as this arch's firmware links them.
$hostNames = Get-ExportNames "host_exports" $Arch
if ($hostNames -ne $null) { foreach ($k in $hostNames.Keys) { $exports[$k] = $true } }
$missing = @()
Write-Host ""
Write-Host "Undefined symbols:"
& $READELF --dyn-syms $OUT | Select-String "\bUND\b" | ForEach-Object {
    $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
    $sym = $parts[$parts.Length - 1]
    if ($sym -and $sym -ne "UND") {
        if ($exports.ContainsKey($sym)) { Write-Host "  $sym" }
        else { Write-Host "  $sym   <-- NOT EXPORTED"; $missing += $sym }
    }
}
if ($missing.Count -gt 0) {
    Write-Host "Module imports $($missing.Count) symbol(s) the firmware does not export!"
    exit 1
}

if ($Arch -eq "s3") {
    Write-Host "Not published ($OUT stays here): the catalog's files hold the ESP-IDF 5 build."
    exit 0
}
if (-not (Test-Path $DEST)) { New-Item -ItemType Directory $DEST | Out-Null }
if (-not (Test-Path "$DEST\pylib")) { New-Item -ItemType Directory "$DEST\pylib" | Out-Null }
Copy-Item $OUT "$DEST\$(Split-Path $OUT -Leaf)" -Force
Copy-Item "pylib\*" "$DEST\pylib\" -Recurse -Force
Write-Host "Published to $DEST"
if (Test-Path $SRC_MIRROR) {
    Copy-Item $OUT "$SRC_MIRROR\$OUT" -Force
    Write-Host "Copied to $SRC_MIRROR\$OUT"
} else {
    Write-Host "Skipped $SRC_MIRROR (directory missing)"
}
