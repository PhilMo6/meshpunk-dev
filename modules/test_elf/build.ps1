# Build a loadable ELF module for ESP32-S3
# Uses the Xtensa toolchain from PlatformIO
# -Arch s3idf5 (the one build) = idf5/test_elf.app.elf for the S3 boards'
# firmware (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0) and ABI version 5
# in e_ident[EI_ABIVERSION] (../module_abi.ps1).
param(
    [ValidateSet("s3idf5")]
    [string]$Arch = "s3idf5"
)

. (Join-Path $PSScriptRoot "..\module_abi.ps1")

$toolchain = $XTENSA_IDF5_BIN
$OUT = "idf5\test_elf.app.elf"
if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
$CC = "$toolchain\xtensa-esp32s3-elf-gcc.exe"

Write-Host "Compiling test_elf module..."

# Compile as position-independent shared object.
# Undefined symbols (host_* functions) are resolved at load time by the ELF loader.
& $CC -shared -fPIC -fno-common `
    -Os -mlongcalls `
    -nostartfiles -nodefaultlibs -nostdlib `
    "-Wl,-e,main" `
    -o $OUT `
    main.c

if ($LASTEXITCODE -eq 0) {
    Set-ElfAbiVersion $OUT $XTENSA_ABI_IDF5
    $size = (Get-Item $OUT).Length
    Write-Host "Success: $OUT ($size bytes)"

    # Show ELF info
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
    Write-Host "`n--- ELF Header ---"
    & $READELF -h $OUT
    Write-Host "`n--- Dynamic symbols ---"
    & $READELF --dyn-syms $OUT
} else {
    Write-Host "Build failed!"
    exit 1
}
