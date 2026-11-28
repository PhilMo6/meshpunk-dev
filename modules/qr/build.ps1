# Build the QR decoder plugin (plugin.c + quirc/, see quirc/MESHPUNK.md).
#   -Variant s3idf5 (default)  idf5/qr.plugin.elf, the ESP32-S3 boards'
#                              ESP-IDF 5 firmware (s3/): the IDF 5 Xtensa
#                              toolchain (GCC 14.2.0), ABI version 5 in
#                              e_ident[EI_ABIVERSION] (../module_abi.ps1)
#   -Variant rv32              qr.plugin.rv32.elf, the T-Display P4: the
#                              riscv32-esp toolchain with the P4 firmware's
#                              ISA and float ABI (rv32imafc, ilp32f),
#                              -mno-relax, and no -lgcc (the rv32 libgcc.a is
#                              not position-independent: every import must be
#                              in plugin_exports[])
# The plugin host is ABI 3 (src/plugin/plugin_abi.h), which the firmware has
# from FW_API 17: there is no build for the S3 boards' Arduino 2 firmware.
# Both builds are published to the Dev catalog repo (meshpunk-apps-dev beside
# this repo): the QR Scanner app's folder, apps/QR_Scanner (the app loads
# qr.plugin.elf, and the P4's loader opens the .rv32.elf beside it,
# elf_arch_path), and the module-src mirror at this tree's paths. The rv32
# build is also staged in data/lua/apps/Tools/QR Scanner, the T-Display P4's
# preinstalled app (data_filter.py BOARD_ONLY).
# Template: modules/stt/build.ps1. C (gnu11), -O2, hidden visibility with
# plugin_ops the one export, -Bsymbolic. The UND audit must show only names
# in plugin_exports[] (src/plugin/plugin.cpp).
# quirc's settings: quirc/MESHPUNK.md.
param(
    [ValidateSet("s3idf5", "rv32")]
    [string]$Variant = "s3idf5"
)

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $here

. (Join-Path $here "..\module_abi.ps1")

if ($Variant -eq "rv32") {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-riscv32-esp\bin"
    $CC      = "$toolchain\riscv32-esp-elf-gcc.exe"
    $READELF = "$toolchain\riscv32-esp-elf-readelf.exe"
    $ARCH    = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mno-relax")
    $ARCH_LD = @("-Wl,--no-relax")
    $LIBS    = @()
    $OUT     = "qr.plugin.rv32.elf"
    $REGIONS = 65534
} else {
    $CC      = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-gcc.exe"
    $READELF = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-readelf.exe"
    $ARCH    = @("-mlongcalls")
    $ARCH_LD = @()
    $LIBS    = @("-lgcc")
    if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    $OUT     = "idf5\qr.plugin.elf"
    $REGIONS = 16382
}

$CFLAGS = $ARCH + @(
    "-fPIC", "-fno-common", "-O2",
    "-ffunction-sections", "-fdata-sections",
    "-fvisibility=hidden", "-std=gnu11", "-Wall",
    "-DNDEBUG",
    "-DQUIRC_FLOAT_TYPE=float", "-DQUIRC_USE_TGMATH",
    "-DQUIRC_HOST_ALLOC", "-DQUIRC_GRID_HOOK", "-DQUIRC_STATIC_WORK",
    "-DQUIRC_MAX_REGIONS=$REGIONS"
)
$LDFLAGS = @(
    "-shared", "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc",
    "-Wl,-Bsymbolic"
) + $ARCH_LD

$SRC = @("plugin.c", "quirc\quirc.c", "quirc\identify.c", "quirc\decode.c", "quirc\version_db.c")

Write-Host "  CC   $($SRC -join ' ') -> $OUT (QUIRC_MAX_REGIONS $REGIONS)"
& $CC @CFLAGS @LDFLAGS -o $OUT @SRC @LIBS
if ($LASTEXITCODE -ne 0) {
    Write-Host "Build failed!"
    exit 1
}
if ($Variant -eq "s3idf5") { Set-ElfAbiVersion $OUT $XTENSA_ABI_IDF5 }
Write-Host "Success: $OUT ($((Get-Item $OUT).Length) bytes)"

Write-Host ""
Write-Host "Undefined symbols (each must be in plugin_exports[], src/plugin/plugin.cpp):"
$exported = Get-ExportNames "plugin_exports" $Variant "src\plugin\plugin.cpp"
$missing = @()
& $READELF -W --dyn-syms $OUT | Select-String "\bUND\b" | ForEach-Object {
    $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
    $sym = $parts[$parts.Length - 1]
    if ($sym -and $sym -ne "UND" -and $sym -ne "Name") {
        if ($exported -eq $null -or -not $exported.ContainsKey($sym)) {
            Write-Host "  $sym   <-- NOT IN plugin_exports[]"
            $missing += $sym
        } else {
            Write-Host "  $sym"
        }
    }
}
if ($exported -eq $null) {
    Write-Host "ERROR: plugin_exports[] not found in src\plugin\plugin.cpp"
    exit 1
}
if ($missing.Count -gt 0) {
    Write-Host "ERROR: $($missing.Count) symbol(s) missing from plugin_exports[] - the plugin WILL fail to load"
    exit 1
}

Write-Host ""
$ops = & $READELF --dyn-syms $OUT | Select-String " plugin_ops$"
if ($ops) {
    Write-Host "plugin_ops export: OK"
} else {
    Write-Host "ERROR: plugin_ops is NOT exported!"
    exit 1
}

Write-Host ""
Write-Host "Memory image:"
& $READELF -W -l $OUT | Select-String "LOAD"

# Publish to the Dev catalog repo: the app's folder and the module-src mirror.
$apps = Join-Path $here "..\..\..\meshpunk-apps-dev"
if (Test-Path $apps) {
    $appDir = Join-Path $apps "apps\QR_Scanner"
    $srcDir = Join-Path $apps "module-src\qr"
    if (-not (Test-Path $srcDir)) { New-Item -ItemType Directory $srcDir | Out-Null }
    $name = Split-Path -Leaf $OUT
    Copy-Item $OUT (Join-Path $appDir $name) -Force
    foreach ($f in @("plugin.c", "build.ps1", "NOTICE", "LICENSE-APACHE-2.0")) {
        if (Test-Path $f) { Copy-Item $f (Join-Path $srcDir $f) -Force }
    }
    $qdst = Join-Path $srcDir "quirc"
    if (-not (Test-Path $qdst)) { New-Item -ItemType Directory $qdst | Out-Null }
    Copy-Item "quirc\*" $qdst -Force
    if ($Variant -eq "s3idf5") {
        $idst = Join-Path $srcDir "idf5"
        if (-not (Test-Path $idst)) { New-Item -ItemType Directory $idst | Out-Null }
        Copy-Item $OUT (Join-Path $idst $name) -Force
    } else {
        Copy-Item $OUT (Join-Path $srcDir $name) -Force
    }
    Write-Host ""
    Write-Host "Published $name to apps\QR_Scanner and module-src\qr"
}
if ($Variant -eq "rv32") {
    $pre = Join-Path $here "..\..\data\lua\apps\Tools\QR Scanner"
    if (Test-Path $pre) {
        Copy-Item $OUT (Join-Path $pre (Split-Path -Leaf $OUT)) -Force
        Write-Host "Staged $(Split-Path -Leaf $OUT) in data\lua\apps\Tools\QR Scanner"
    }
}
