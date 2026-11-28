# Build the ESPSERIAL dynamic driver (match 0A/*/*, Espressif VID): peer link + flasher.
# Self-contained module source (main.cpp + usb_shim.h).
#
# SDK template notes:
#  - no -Wl,-e,main: drivers have no entry point; the core elf_lookup()s the
#    exported `usbdrv_ops` struct instead
#  - --no-relax + -z nocombreloc: the pcxt-discovered binutils workarounds
#  - UND audit at the end must show ONLY driver_exports[] symbols
#    (src/elf_host.cpp): mem*/str*/snprintf/vsnprintf
#  - -fno-builtin-snprintf: gcc turns snprintf of a plain literal into
#    strcpy, which driver_exports[] does not have

#
# -Arch s3 (default) = the driver for the S3 boards' Arduino 2 firmware,
# unchanged; -Arch s3idf5 = idf5/espserial.drv.elf for the S3 boards'
# ESP-IDF 5 firmware (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0), ABI
# version 5 in e_ident[EI_ABIVERSION] (../module_abi.ps1), and the UND list
# checked against driver_exports[] (a miss fails the build); -Arch rv32 =
# espserial.drv.rv32.elf for the T-Display P4 (the mtlite / meshcore
# modules' pattern): the riscv32-esp toolchain, the P4 firmware's ISA and
# float ABI (rv32imafc, ilp32f), -mno-relax, and no -lgcc (the toolchain's
# libgcc.a is not position-independent: every builtin comes from
# driver_exports[]).
param(
    [ValidateSet("s3", "s3idf5", "rv32")]
    [string]$Arch = "s3"
)

. (Join-Path $PSScriptRoot "..\module_abi.ps1")

$ARCH_CFLAGS = @("-mlongcalls")
$LIBS = @("-lgcc")
if ($Arch -eq "rv32") {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-riscv32-esp\bin"
    $CXX     = "$toolchain\riscv32-esp-elf-g++.exe"
    $READELF = "$toolchain\riscv32-esp-elf-readelf.exe"
    $OUT = "espserial.drv.rv32.elf"
    $ARCH_CFLAGS = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mno-relax")
    $LIBS = @()
} else {
    if ($Arch -eq "s3idf5") {
        $toolchain = $XTENSA_IDF5_BIN
        $OUT = "idf5\espserial.drv.elf"
        if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    } else {
        $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp32s3\bin"
        $OUT = "espserial.drv.elf"
    }
    $CXX     = "$toolchain\xtensa-esp32s3-elf-g++.exe"
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
}

$SRC = "main.cpp"

$FLAGS = @(
    "-shared", "-fPIC", "-fno-common", "-Os"
) + $ARCH_CFLAGS + @(
    "-ffunction-sections", "-fdata-sections",
    "-fno-rtti", "-fno-exceptions", "-std=gnu++17",
    "-fno-builtin-snprintf",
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
Write-Host "Success: $OUT ($([math]::Round($size / 1KB)) KB)"

Write-Host ""
Write-Host "Undefined symbols (each must be in driver_exports[], src/elf_host.cpp):"
$exported = if ($Arch -ne "s3") { Get-ExportNames "driver_exports" $Arch } else { $null }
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
Write-Host "Install: copy espserial.drv.elf + match to L:/usb_drivers/espserial/ (or the"
Write-Host "SD mirror) on the HOST-role device, start USB host, cable to the other device."
Write-Host "NOTE: requires firmware with the driver command + file api (FW_API >= 15)."
