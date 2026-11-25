# Build the DOGFOOD dynamic USB keyboard driver: the firmware's own
# src/usb/usb_drv_hid.cpp compiled as a .drv.elf module (-DUSB_DRV_MODULE).
# Loading it (L:/usb_drivers/kbd/ + replug) suppresses the built-in "kbd"
# driver — the dynamic path must behave identically to the built-in.
#
# SDK template notes (copy for new drivers):
#  - no -Wl,-e,main: drivers have no entry point; the core elf_lookup()s the
#    exported `usbdrv_ops` struct instead
#  - --no-relax + -z nocombreloc: the pcxt-discovered binutils workarounds
#  - UND audit at the end must show ONLY driver_exports[] symbols
#    (src/elf_host.cpp): mem*/str*/snprintf/vsnprintf
#
# -Arch s3 (default) = the driver for the S3 boards' Arduino 2 firmware,
# unchanged; -Arch s3idf5 = idf5/kbd.drv.elf for the S3 boards' ESP-IDF 5
# firmware (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0), ABI version 5 in
# e_ident[EI_ABIVERSION] (../module_abi.ps1), and the UND list checked
# against driver_exports[] (a miss fails the build).
param(
    [ValidateSet("s3", "s3idf5")]
    [string]$Arch = "s3"
)

. (Join-Path $PSScriptRoot "..\module_abi.ps1")

if ($Arch -eq "s3idf5") {
    $toolchain = $XTENSA_IDF5_BIN
    $OUT = "idf5\kbd.drv.elf"
    if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
} else {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp32s3\bin"
    $OUT = "kbd.drv.elf"
}
$CXX     = "$toolchain\xtensa-esp32s3-elf-g++.exe"
$READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"

$SRC = "..\..\src\usb\usb_drv_hid.cpp"

$FLAGS = @(
    "-shared", "-fPIC", "-fno-common", "-Os", "-mlongcalls",
    "-ffunction-sections", "-fdata-sections",
    "-fno-rtti", "-fno-exceptions", "-std=gnu++17",
    "-DUSB_DRV_MODULE",
    "-I.",
    "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc"
)

Write-Host "  CXX  $SRC -> $OUT"
& $CXX @FLAGS -o $OUT $SRC "-lgcc"
if ($LASTEXITCODE -ne 0) {
    Write-Host "Compilation failed!"
    exit 1
}
if ($Arch -eq "s3idf5") { Set-ElfAbiVersion $OUT $XTENSA_ABI_IDF5 }

$size = (Get-Item $OUT).Length
Write-Host "Success: $OUT ($([math]::Round($size / 1KB)) KB)"

Write-Host ""
Write-Host "Undefined symbols (each must be in driver_exports[], src/elf_host.cpp):"
$exported = if ($Arch -eq "s3idf5") { Get-ExportNames "driver_exports" $Arch } else { $null }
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
Write-Host "Install (dogfood test): copy kbd.drv.elf + match to L:/usb_drivers/kbd/"
Write-Host "on the device, then replug the keyboard. '.disabled' file restores"
Write-Host "the built-in driver on the next plug."
