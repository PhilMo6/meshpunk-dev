# Build snes9x (retro-go pure-C port) as a loadable ELF module
# for ESP32-S3 T-Deck. Uses the Xtensa toolchain from PlatformIO.
#
# -Arch s3 (default) = the Xtensa artifact snes.app.elf for the S3 boards'
# Arduino 2 firmware, unchanged.
# -Arch s3idf5 = idf5/snes.app.elf for the S3 boards' ESP-IDF 5 firmware
# (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0), objects in obj-s3idf5/,
# the Xtensa .iram.text flags and audit as for s3, ABI version 5 in
# e_ident[EI_ABIVERSION] (../module_abi.ps1), and the UND audit below
# hard-fails as for rv32.
# -Arch rv32 = snes.app.rv32.elf for the T-Display P4 (the gameboy module's
# pattern): the riscv32-esp toolchain, the P4 firmware's ISA and float ABI
# (rv32imafc, ilp32f), -mno-relax, objects in obj-rv32/, and no -lgcc: the
# rv32 libgcc.a is not position-independent, so every builtin comes from
# host_exports[] (src/elf_host.cpp) and the UND audit below hard-fails on
# anything else. The loader leaves .iram.text where it was loaded on RISC-V
# (lib/elf_loader/elf_loader.c), so the rv32 build drops the Xtensa section
# flags and the l32r audit.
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
    $ARCH_LDFLAGS = @("-Wl,--no-relax")
    $LIBS = @()
    $OUT = "snes.app.rv32.elf"
    $obj_dir = "obj-rv32"
} else {
    if ($Arch -eq "s3idf5") {
        $toolchain = $XTENSA_IDF5_BIN
        $ABI_VERSION = $XTENSA_ABI_IDF5
        $OUT = "idf5\snes.app.elf"
        $obj_dir = "obj-s3idf5"
        if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    } else {
        $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp32s3\bin"
        $OUT = "snes.app.elf"
        $obj_dir = "obj"
    }
    $CC = "$toolchain\xtensa-esp32s3-elf-gcc.exe"
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
    $OBJDUMP = "$toolchain\xtensa-esp32s3-elf-objdump.exe"
    $ARCH_CFLAGS = @("-mlongcalls")
    $ARCH_LDFLAGS = @()
    $LIBS = @("-lgcc")
}

$S9X = "snes9x-src\src"

# Common compiler flags (per-file -O flag added below)
$CFLAGS = $ARCH_CFLAGS + @(
    "-shared", "-fPIC", "-fno-common",
    # Hidden visibility + -Bsymbolic below: internal globals bind directly
    # (RELATIVE relocs, no GOT double-hop). Plain -fno-PIC is rejected by
    # the xtensa BFD linker.
    "-fvisibility=hidden",
    "-ffunction-sections", "-fdata-sections",
    "-fno-strict-aliasing",
    "-I$S9X",
    "-DLSB_FIRST",
    "-DRIGHTSHIFT_IS_SAR",
    "-DPIXEL_FORMAT=RGB565",
    "-include", "stdio.h",
    "-Wno-implicit-function-declaration",
    "-Wno-unused-variable",
    "-Wno-unused-but-set-variable",
    "-Wno-pointer-to-int-cast",
    "-Wno-int-conversion",
    "-Wno-format"
)

$LDFLAGS = @(
    "-nostartfiles", "-nodefaultlibs", "-nostdlib"
) + $LIBS + $ARCH_LDFLAGS + @(
    "-Wl,-e,main",
    "-Wl,-Bsymbolic",
    # Keep .rel.dyn uncombined — combreloc trips an elf32-xtensa BFD assert.
    "-Wl,-z,nocombreloc",
    "-Wl,--gc-sections"
)

# 65C816 + SPC700 interpreters, PPU render and audio DSP: -O2. Rest: -Os.
# soundux.c is hot since pull audio: S9xMixSamples runs 22050 samples/s on
# the firmware sound task.
$hot = @(
    "cpuexec.c", "cpuops.c", "getset.c",
    # SA-1: the second 65816 interpreter and its bus accessors — same
    # rationale as cpuops/getset.
    "sa1.c", "sa1cpu.c",
    "ppu.c", "gfx.c", "tile.c", "dma.c",
    "spc700.c", "apu_blargg.c", "dsp.c",
    "soundux.c", "fastrender.c",
    # GSU interpreter: a 603-case opcode dispatch, the one shape where -O2
    # reliably beats -Os. SuperFX carts are bound by it.
    "fxemu.c"
)

# snes9x core: every .c in the port
$core_sources = Get-ChildItem "$S9X\*.c" | ForEach-Object { $_.FullName }
# Platform glue + fast-path renderer
$glue_sources = @("main_tdeck.c", "fastrender.c")

if (-not (Test-Path $obj_dir)) { New-Item -ItemType Directory $obj_dir | Out-Null }

# Newest header mtime anywhere under the source tree. Headers are shared, so a
# single header edit can affect any object. We do not parse per-file #includes;
# if ANY header is newer than an object, that object is stale and recompiles.
$headers = Get-ChildItem -Path $S9X -Filter *.h -Recurse -ErrorAction SilentlyContinue
$newest_header = if ($headers) {
    ($headers | Measure-Object -Property LastWriteTime -Maximum).Maximum
} else { [DateTime]::MinValue }

$objects = @()
$failed = $false

foreach ($src in ($core_sources + ($glue_sources | ForEach-Object { (Get-Item $_).FullName }))) {
    $name = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $obj = "$obj_dir/$name.o"
    $objects += $obj

    # Recompile if the source OR any header is newer than the object.
    if ((Test-Path $obj) `
        -and ((Get-Item $src).LastWriteTime -le (Get-Item $obj).LastWriteTime) `
        -and ($newest_header -le (Get-Item $obj).LastWriteTime)) {
        continue
    }

    $srcname = [System.IO.Path]::GetFileName($src)
    $opt = if ($hot -contains $srcname) { "-O2" } else { "-Os" }
    # fastrender.c lands in .iram.text, which the ELF loader relocates into
    # internal SRAM as a unit. -mtext-section-literals emits each literal pool
    # inside that section; the default emits them to .literal, and the move
    # would change the l32r distance to them. Audited after linking.
    # fxemu.c also gets -fno-jump-tables: a switch table is emitted as data
    # inside .iram.text, where the l32r audit below reads it as code and
    # reports false escapes. Without it the switch becomes a decision tree.
    $extra = if ($Arch -eq "rv32") { @() }
             elseif ($srcname -eq "fastrender.c") { @("-mtext-section-literals") }
             elseif ($srcname -eq "fxemu.c") { @("-mtext-section-literals", "-fno-jump-tables") }
             elseif ($srcname -eq "getset.c") { @("-mtext-section-literals", "-fno-jump-tables") }
             # sa1.c/sa1cpu.c: SA1_HOT functions land in .iram.text (sa1.h).
             elseif ($srcname -eq "sa1.c") { @("-mtext-section-literals", "-fno-jump-tables") }
             elseif ($srcname -eq "sa1cpu.c") { @("-mtext-section-literals", "-fno-jump-tables") }
             else { @() }
    Write-Host "  CC $srcname ($opt)"
    & $CC $CFLAGS $opt $extra -c -o $obj $src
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
& $CC $CFLAGS $LDFLAGS -o $OUT @objects

if ($LASTEXITCODE -ne 0) {
    Write-Host "Link failed!"
    exit 1
}
if ($ABI_VERSION -ne $null) { Set-ElfAbiVersion $OUT $ABI_VERSION }

$size = (Get-Item $OUT).Length
Write-Host "Success: $OUT ($([math]::Round($size/1024, 1)) KB)"

# .iram.text is copied into internal SRAM at load, which changes its distance
# to every other section. Absolute references survive (the loader relocates
# them), but l32r is PC-relative and fixed at link time, so every literal it
# reaches must live inside the section itself. RISC-V: the loader runs the
# section in place (PSRAM), so there is nothing to audit.
$iram = & $READELF -S -W $OUT | Select-String '\.iram\.text\s+PROGBITS\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)'
if ($iram -and $Arch -eq "rv32") {
    $sec_size = [Convert]::ToUInt32($iram.Matches[0].Groups[2].Value, 16)
    Write-Host ""
    Write-Host ".iram.text: $sec_size bytes, run in place from PSRAM on the P4"
} elseif ($iram) {
    $sec_addr = [Convert]::ToUInt32($iram.Matches[0].Groups[1].Value, 16)
    $sec_size = [Convert]::ToUInt32($iram.Matches[0].Groups[2].Value, 16)
    $sec_end  = $sec_addr + $sec_size
    Write-Host ""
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
        Write-Host "  The section is not self-contained and will crash once moved."
        exit 1
    }
    Write-Host "  all $literals l32r targets resolve inside the section"
} else {
    Write-Host ""
    Write-Host "WARNING: no .iram.text section - renderer will run from PSRAM"
}

# Every UND symbol must be resolvable from host_exports[] in src/elf_host.cpp,
# or the module will fail to load on device. Audit at build time instead:
# the table is parsed from the source; a miss is printed for every arch and
# fails the rv32 and s3idf5 builds (the Arduino 2 Xtensa build keeps its
# print-only behaviour).
$exported = Get-ExportNames "host_exports" $Arch
if ($exported -eq $null) {
    Write-Host "WARNING: could not parse host_exports[] from src/elf_host.cpp"
}
$missing = @()
Write-Host ""
Write-Host "Undefined symbols (each must be a host export):"
& $READELF -W --dyn-syms $OUT | Select-String "\bUND\b" | ForEach-Object {
    $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
    $sym = $parts[$parts.Length - 1]
    if ($sym -and $sym -ne "UND" -and $sym -ne "Name") {
        if ($exported -ne $null -and -not $exported.ContainsKey($sym)) {
            Write-Host "  $sym   <-- NOT IN host_exports[]"
            $missing += $sym
        } else {
            Write-Host "  $sym"
        }
    }
}
if ($missing.Count -gt 0 -and $Arch -ne "s3") {
    Write-Host ""
    Write-Host "ERROR: $($missing.Count) symbol(s) missing from host_exports[] - the elf WILL fail to load:"
    $missing | ForEach-Object { Write-Host "  $_" }
    exit 1
}
