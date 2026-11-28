# Build the UVC camera (webcam) dynamic driver (match 0E/*/*).
# Self-contained module source (main.cpp + usb_shim.h).
#
# SDK template notes (modules/usbdrv_mouse/build.ps1):
#  - no -Wl,-e,main: drivers have no entry point; the core elf_lookup()s the
#    exported `usbdrv_ops` struct instead
#  - --no-relax + -z nocombreloc: the pcxt-discovered binutils workarounds
#  - the UND audit at the end must show ONLY driver_exports[] symbols
#    (src/elf_host.cpp): mem*/str*/snprintf/vsnprintf
#
# The driver uses the driver ABI's isochronous pipes and camera socket, which
# the ESP-IDF 5 firmwares have (FW_API 17): there is no build for the S3
# boards' Arduino 2 firmware.
# -Arch s3idf5 (default) = idf5/uvc.drv.elf for the S3 boards' ESP-IDF 5
# firmware (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0), ABI version 5 in
# e_ident[EI_ABIVERSION] (../module_abi.ps1); -Arch rv32 = uvc.drv.rv32.elf
# for the T-Display P4: the riscv32-esp toolchain, the P4 firmware's ISA and
# float ABI (rv32imafc, ilp32f), -mno-relax, and no -lgcc (the toolchain's
# libgcc.a is not position-independent: every builtin comes from
# driver_exports[]).
# Both builds are published to the Dev catalog repo (meshpunk-apps-dev beside
# this repo): the driver's package, drivers/uvc, and the module-src mirror,
# module-src/uvc. The rv32 build and the match file are also staged in
# data/usb_drivers/uvc, the T-Display P4's preinstalled driver
# (data_filter.py BOARD_ONLY).
param(
    [ValidateSet("s3idf5", "rv32")]
    [string]$Arch = "s3idf5"
)

Set-Location $PSScriptRoot
. (Join-Path $PSScriptRoot "..\module_abi.ps1")

$ARCH_CFLAGS = @("-mlongcalls")
$LIBS = @("-lgcc")
if ($Arch -eq "rv32") {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-riscv32-esp\bin"
    $CXX     = "$toolchain\riscv32-esp-elf-g++.exe"
    $READELF = "$toolchain\riscv32-esp-elf-readelf.exe"
    $OUT = "uvc.drv.rv32.elf"
    $ARCH_CFLAGS = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mno-relax")
    $LIBS = @()
} else {
    $toolchain = $XTENSA_IDF5_BIN
    $OUT = "idf5\uvc.drv.elf"
    if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    $CXX     = "$toolchain\xtensa-esp32s3-elf-g++.exe"
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
}

$SRC = "main.cpp"

$FLAGS = @(
    "-shared", "-fPIC", "-fno-common", "-Os"
) + $ARCH_CFLAGS + @(
    "-ffunction-sections", "-fdata-sections",
    "-fno-rtti", "-fno-exceptions", "-std=gnu++17", "-Wall",
    "-DUSB_DRV_MODULE",
    "-I.",
    "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc"
)

Write-Host "  CXX  $SRC -> $OUT"
& $CXX @FLAGS -o $OUT $SRC @LIBS
if ($LASTEXITCODE -ne 0) {
    Write-Host "Compilation failed!"
    exit 1
}
if ($Arch -eq "s3idf5") { Set-ElfAbiVersion $OUT $XTENSA_ABI_IDF5 }

$size = (Get-Item $OUT).Length
Write-Host "Success: $OUT ($size bytes)"

Write-Host ""
Write-Host "Undefined symbols (each must be in driver_exports[], src/elf_host.cpp):"
$exported = Get-ExportNames "driver_exports" $Arch
$missing = @()
& $READELF -W --dyn-syms $OUT | Select-String "\bUND\b" | ForEach-Object {
    $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
    $sym = $parts[$parts.Length - 1]
    if ($sym -and $sym -ne "UND" -and $sym -ne "Name") {
        if ($exported -ne $null -and -not $exported.ContainsKey($sym)) {
            Write-Host "  $sym   <-- NOT IN driver_exports[]"
            $missing += $sym
        } else {
            Write-Host "  $sym"
        }
    }
}
if ($missing.Count -gt 0) {
    Write-Host "ERROR: $($missing.Count) symbol(s) missing from driver_exports[] - the driver WILL fail to load"
    exit 1
}

Write-Host ""
$ops = & $READELF --dyn-syms $OUT | Select-String " usbdrv_ops$"
if ($ops) {
    Write-Host "usbdrv_ops export: OK"
} else {
    Write-Host "ERROR: usbdrv_ops is NOT exported!"
    exit 1
}

Write-Host ""
Write-Host "Memory image (the driver pool holds 96 KB for every loaded driver):"
& $READELF -W -l $OUT | Select-String "LOAD"

$name = Split-Path -Leaf $OUT
$apps = Join-Path $PSScriptRoot "..\..\..\meshpunk-apps-dev"
if (Test-Path $apps) {
    $pkg = Join-Path $apps "drivers\uvc"
    $src = Join-Path $apps "module-src\uvc"
    foreach ($d in @($pkg, $src)) {
        if (-not (Test-Path $d)) { New-Item -ItemType Directory $d | Out-Null }
    }
    Copy-Item $OUT (Join-Path $pkg $name) -Force
    Copy-Item "match" (Join-Path $pkg "match") -Force
    foreach ($f in @("main.cpp", "usb_shim.h", "match", "build.ps1", "NOTICE", "LICENSE")) {
        Copy-Item $f (Join-Path $src $f) -Force
    }
    if ($Arch -eq "s3idf5") {
        $idst = Join-Path $src "idf5"
        if (-not (Test-Path $idst)) { New-Item -ItemType Directory $idst | Out-Null }
        Copy-Item $OUT (Join-Path $idst $name) -Force
    } else {
        Copy-Item $OUT (Join-Path $src $name) -Force
    }
    Write-Host ""
    Write-Host "Published $name to drivers\uvc and module-src\uvc"
}
if ($Arch -eq "rv32") {
    $pre = Join-Path $PSScriptRoot "..\..\data\usb_drivers\uvc"
    if (-not (Test-Path $pre)) { New-Item -ItemType Directory -Force $pre | Out-Null }
    Copy-Item $OUT (Join-Path $pre $name) -Force
    Copy-Item "match" (Join-Path $pre "match") -Force
    Write-Host "Staged $name and match in data\usb_drivers\uvc"
}
