# Build Doom as a loadable ELF module for ESP32-S3 T-Deck
# Uses the Xtensa toolchain from PlatformIO
#
# -Arch s3 (default) = the Xtensa artifact doom.app.elf for the S3 boards'
# Arduino 2 firmware, unchanged; not published (the catalog's files hold
# the ESP-IDF 5 build, behind min_fw 17).
# -Arch s3idf5 = idf5/doom.app.elf for the S3 boards' ESP-IDF 5 firmware
# (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0), objects in obj-s3idf5/,
# ABI version 5 in e_ident[EI_ABIVERSION] (../module_abi.ps1), and the UND
# audit below hard-fails as for rv32.
# -Arch rv32 = doom.app.rv32.elf for the T-Display P4 (the gameboy module's
# pattern): the riscv32-esp toolchain, the P4 firmware's ISA and float ABI
# (rv32imafc, ilp32f), -mno-relax, objects in obj-rv32/, and no -lgcc: the
# rv32 libgcc.a is not position-independent, so every builtin comes from
# host_exports[] (src/elf_host.cpp) and the UND audit below hard-fails on
# anything else.
# s3idf5 and rv32 are published to the Dev catalog repo, meshpunk-apps-dev
# beside this repo: apps/Doom (the catalog's files, the ESP-IDF 5 build as
# doom.app.elf, and files_rv32) and its module-src mirror (the same paths as
# here). The stable catalog gets them through its promote script.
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
    $OUT = "doom.app.rv32.elf"
    $obj_dir = "obj-rv32"
} else {
    if ($Arch -eq "s3idf5") {
        $toolchain = $XTENSA_IDF5_BIN
        $ABI_VERSION = $XTENSA_ABI_IDF5
        $OUT = "idf5\doom.app.elf"
        $obj_dir = "obj-s3idf5"
        if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    } else {
        $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp32s3\bin"
        $OUT = "doom.app.elf"
        $obj_dir = "obj"
    }
    $CC = "$toolchain\xtensa-esp32s3-elf-gcc.exe"
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
    $ARCH_CFLAGS = @("-mlongcalls")
    $ARCH_LDFLAGS = @()
    $LIBS = @("-lgcc")
}

$DG = "doomgeneric-src/doomgeneric"

# Common compiler flags (per-file -Os/-O2 chosen below)
$CFLAGS = $ARCH_CFLAGS + @(
    "-shared", "-fPIC", "-fno-common",
    "-DDOOMGENERIC_RESX=320",
    "-DDOOMGENERIC_RESY=200",
    "-DNDEBUG",                # assert() in vendored opl/ code would pull __assert_func
    "-I$DG", "-Iopl", "-Inet", "-I.",
    "-Wno-implicit-function-declaration",
    "-Wno-int-conversion",
    "-Wno-pointer-to-int-cast"
)

# Hot audio path gets -O2 (pcxt precedent); everything else -Os
$hot = @("dbopl.c", "opl_tdeck.c")

$LDFLAGS = @(
    "-nostartfiles", "-nodefaultlibs", "-nostdlib"
) + $LIBS + $ARCH_LDFLAGS + @(
    "-Wl,-e,main"
)

# All doomgeneric source files EXCEPT platform-specific ones we replace
$DG_EXCLUDE = @(
    "doomgeneric_sdl.c", "doomgeneric_win.c", "doomgeneric_xlib.c",
    "doomgeneric_soso.c", "doomgeneric_sosox.c", "doomgeneric_emscripten.c",
    "doomgeneric_allegro.c", "doomgeneric_linuxvt.c",
    # w_file_stdc.c is INCLUDED — uses streaming fopen/fread (SPI-locked by host)
    "i_sdlmusic.c", "i_sdlsound.c",  # no SDL
    "i_allegromusic.c", "i_allegrosound.c",  # no Allegro
    "icon.c",                  # SDL icon, not needed
    "dummy.c"                  # doomgeneric's stand-ins for the netcode
                               # globals (drone, net_client_connected) —
                               # the real ones come from net/net_client.c
)

$dg_sources = Get-ChildItem "$DG\*.c" | Where-Object {
    $DG_EXCLUDE -notcontains $_.Name
} | ForEach-Object { $_.FullName }

# Our platform files
$tdeck_sources = @(
    "main_tdeck.c",
    "doomgeneric_tdeck.c",
    "i_tdeck_sound.c",
    "net_tdeck.c",          # UDP (WiFi) + USB-cable transports, -netgame spec
    "net_tdeck_wait.c"      # status screen + connect/launch waits
)

# Multiplayer: Chocolate Doom 2.2.1 netcode (net/), transports above
$net_sources = Get-ChildItem "net\*.c" | ForEach-Object { $_.FullName }

# OPL music: chocolate-doom 2.2.1 player + DBOPL synth + T-Deck backend
$opl_sources = @(
    "opl/opl_tdeck.c",
    "opl/dbopl.c",
    "opl/opl_queue.c",
    "opl/i_oplmusic.c",
    "opl/midifile.c"
)

$all_sources = $tdeck_sources + $opl_sources + $net_sources + $dg_sources

Write-Host "Compiling Doom module ($($all_sources.Count) source files)..."
Write-Host "  Resolution: 320x200"

# Compile all sources into object files first, then link
if (-not (Test-Path $obj_dir)) { New-Item -ItemType Directory $obj_dir | Out-Null }

$objects = @()
$failed = $false

foreach ($src in $all_sources) {
    $name = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $obj = "$obj_dir/$name.o"
    $objects += $obj

    # Only recompile if source is newer than object
    if ((Test-Path $obj) -and ((Get-Item $src).LastWriteTime -le (Get-Item $obj).LastWriteTime)) {
        continue
    }

    $srcname = [System.IO.Path]::GetFileName($src)
    $opt = if ($hot -contains $srcname) { "-O2" } else { "-Os" }
    Write-Host "  CC $name.c ($opt)"
    & $CC $CFLAGS $opt -c -o $obj $src
    if ($LASTEXITCODE -ne 0) {
        Write-Host "  FAILED: $name.c"
        $failed = $true
    }
}

if ($failed) {
    Write-Host "Compilation failed!"
    exit 1
}

Write-Host "Linking..."
& $CC $CFLAGS $LDFLAGS -o $OUT @objects

if ($LASTEXITCODE -eq 0) {
    if ($ABI_VERSION -ne $null) { Set-ElfAbiVersion $OUT $ABI_VERSION }
    $size = (Get-Item $OUT).Length
    Write-Host "Success: $OUT ($([math]::Round($size/1024, 1)) KB)"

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
    Write-Host ""
    if ($missing.Count -gt 0 -and $Arch -ne "s3") {
        Write-Host "ERROR: $($missing.Count) symbol(s) missing from host_exports[] - the elf WILL fail to load:"
        $missing | ForEach-Object { Write-Host "  $_" }
        exit 1
    }

    if ($Arch -eq "s3") {
        Write-Host "Not published ($OUT stays here): the catalog's files hold the ESP-IDF 5 build."
        exit 0
    }
    # Publish: Doom is a store app; the elf lives in meshpunk-apps-dev/apps/Doom
    # under its catalog name and in its module-src mirror at this tree's path
    # (the firmware data tree has no Doom dir).
    $PUB = Split-Path $OUT -Leaf
    foreach ($dest in @("..\..\..\meshpunk-apps-dev\apps\Doom\$PUB",
                        "..\..\..\meshpunk-apps-dev\module-src\doom\$OUT")) {
        if (Test-Path (Split-Path $dest)) {
            Copy-Item $OUT $dest -Force
            Write-Host "Copied to $dest"
        } else {
            Write-Host "Skipped $dest (directory missing)"
        }
    }
} else {
    Write-Host "Link failed!"
    exit 1
}
