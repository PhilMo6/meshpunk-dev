# Build the Bluetooth Input protocol (BLE slot, BLE protocol ABI 3):
#   blehid.cpp -> idf5\blehid.bleproto.elf   (S3 boards, IDF 5 Xtensa, -Arch s3idf5)
#              -> blehid.bleproto.rv32.elf   (T-Display P4, -Arch rv32)
# The link rules, the ABI byte and the UND audit are those of the other
# protocol modules (modules/slottest/build.ps1): every import must be in
# proto_exports[] (src/elf_host.cpp), and bleproto_ops must be exported.
#
# Run from this folder: powershell -ExecutionPolicy Bypass -File ./build.ps1 [-Arch rv32]
# Device pickup: L:/meshpunk/ble_protos/blehid/ on the internal drive.
param(
    [ValidateSet("s3idf5", "rv32")]
    [string]$Arch = "s3idf5"
)

$DEV = Join-Path $PSScriptRoot "..\.."
. (Join-Path $DEV "modules\module_abi.ps1")
$ABI_VERSION = $null

if ($Arch -eq "rv32") {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-riscv32-esp\bin"
    $CXX     = "$toolchain\riscv32-esp-elf-g++.exe"
    $READELF = "$toolchain\riscv32-esp-elf-readelf.exe"
    $OUT     = "blehid.bleproto.rv32.elf"
    $ARCH_CFLAGS = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mno-relax")
    $LIBS = @()
} else {
    $toolchain = $XTENSA_IDF5_BIN
    $ABI_VERSION = $XTENSA_ABI_IDF5
    $CXX     = "$toolchain\xtensa-esp32s3-elf-g++.exe"
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
    if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    $OUT     = "idf5\blehid.bleproto.elf"
    $ARCH_CFLAGS = @("-mlongcalls")
    $LIBS = @("-lm", "-lgcc")
}

$FLAGS = @(
    "-shared", "-fPIC", "-fno-common", "-Os"
) + $ARCH_CFLAGS + @(
    "-ffunction-sections", "-fdata-sections",
    "-fno-rtti", "-fno-exceptions", "-std=gnu++17",
    "-I$DEV\src\radio",
    "-I$DEV\lib\lua",
    "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc"
)

$hostSrc = Get-Content (Join-Path $DEV "src\elf_host.cpp") -Raw
$tbl = [regex]::Match($hostSrc, 'proto_exports\[\]\s*=\s*\{(.*?)\n\};', 'Singleline')
if (-not $tbl.Success) { Write-Host "ERROR: could not parse proto_exports[]"; exit 1 }
$tblBody = $tbl.Groups[1].Value
if ($Arch -ne "rv32") {
    $tblBody = [regex]::Replace($tblBody, '#if defined\(__riscv\).*?#endif', '', 'Singleline')
}
$exported = New-Object System.Collections.Hashtable ([System.StringComparer]::Ordinal)
foreach ($em in [regex]::Matches($tblBody, '\{\s*"([^"]+)"')) { $exported[$em.Groups[1].Value] = $true }

Write-Host "  CXX  blehid.cpp -> $OUT"
& $CXX @FLAGS -o $OUT blehid.cpp @LIBS
if ($LASTEXITCODE -ne 0) { Write-Host "Compilation failed!"; exit 1 }
if ($ABI_VERSION -ne $null) { Set-ElfAbiVersion $OUT $ABI_VERSION }
Write-Host "Success: $OUT ($((Get-Item $OUT).Length) bytes)"

$missing = @()
& $READELF -W --dyn-syms $OUT | Select-String "\bUND\b" | ForEach-Object {
    $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
    $sym = $parts[$parts.Length - 1]
    if ($sym -and $sym -ne "UND" -and $sym -ne "Name") {
        if ($exported.ContainsKey($sym)) { Write-Host "  $sym" }
        else { Write-Host "  $sym   <-- NOT IN proto_exports[]"; $missing += $sym }
    }
}
if ($missing.Count -gt 0) { Write-Host "ERROR: $($missing.Count) symbol(s) missing from proto_exports[]"; exit 1 }
Write-Host "UND audit: all resolved by proto_exports[]"
if (& $READELF -W --dyn-syms $OUT | Select-String " bleproto_ops$") { Write-Host "bleproto_ops export: OK" }
else { Write-Host "ERROR: bleproto_ops is NOT exported"; exit 1 }
