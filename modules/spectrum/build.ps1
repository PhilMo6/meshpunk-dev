# Build the spectrum protocols: one protocol per protocol slot, each with
# the id "spectrum" and the Lua bindings _spec_<slot>_info / _start / _read /
# _stop (README.md). A source that does not exist yet is skipped with a line.
#
#   spectrum_lora.cpp    -> spectrum.loraproto[.rv32].elf    (loraproto_ops)
#   spectrum_ble.cpp     -> spectrum.bleproto[.rv32].elf     (bleproto_ops)
#   spectrum_wifi.cpp    -> spectrum.wifiproto[.rv32].elf    (wifiproto_ops)
#   spectrum_cc1101.cpp  -> spectrum.cc1101proto.rv32.elf    (cc1101proto_ops)
#   spectrum_nrf24.cpp   -> spectrum.nrf24proto.rv32.elf     (nrf24proto_ops)
#   spectrum_nfc.cpp     -> spectrum.nfcproto.rv32.elf       (nfcproto_ops)
# The keyboard chips' slots exist on the T-Display P4 only, so their three
# protocols are built with -Arch rv32 only.
#
# Link rules (modules/mtlite/build.ps1's):
#  - no -Wl,-e,main: a protocol has no entry point; the loader elf_lookup()s
#    the exported ops table instead
#  - --no-relax, and -z nocombreloc, which keeps the R_XTENSA_RTLD
#    relocations where BFD's xtensa backend expects them
#  - Xtensa: -lm -lgcc statically; RISC-V: neither, because the toolchain's
#    libgcc.a and libm.a are not position-independent, so every helper a
#    module calls comes from proto_exports[] (the sources use integers and
#    single-precision floats only)
#  - the UND audit below fails the build on any import that proto_exports[]
#    (src/elf_host.cpp) lacks; for an Xtensa build the table's
#    `#if defined(__riscv)` part is left out, since only the T-Display P4
#    firmware compiles it
#
# -Arch s3idf5 (default) builds idf5/<name>.elf for the S3 boards' firmware
# (s3/): the IDF 5 Xtensa toolchain (GCC 14.2.0) and ABI version 5 in
# e_ident[EI_ABIVERSION] (../module_abi.ps1). -Arch rv32 builds
# <name>.rv32.elf for the T-Display P4: the riscv32-esp toolchain, the P4
# firmware's ISA and float ABI (rv32imafc, ilp32f) and -mno-relax.
#
# Run from this folder: powershell -ExecutionPolicy Bypass -File ./build.ps1 [-Arch rv32]
param(
    [ValidateSet("s3idf5", "rv32")]
    [string]$Arch = "s3idf5"
)

. (Join-Path $PSScriptRoot "..\module_abi.ps1")
$ABI_VERSION = $null      # e_ident[EI_ABIVERSION] to write after each link
$OUT_DIR = "."

if ($Arch -eq "rv32") {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-riscv32-esp\bin"
    $CXX     = "$toolchain\riscv32-esp-elf-g++.exe"
    $READELF = "$toolchain\riscv32-esp-elf-readelf.exe"
    $ARCH_EXT = ".rv32.elf"
    $ARCH_CFLAGS = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mno-relax")
    $LIBS = @()
} else {
    $toolchain = $XTENSA_IDF5_BIN
    $ABI_VERSION = $XTENSA_ABI_IDF5
    $OUT_DIR = "idf5"
    if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    $CXX     = "$toolchain\xtensa-esp32s3-elf-g++.exe"
    $READELF = "$toolchain\xtensa-esp32s3-elf-readelf.exe"
    $ARCH_EXT = ".elf"
    $ARCH_CFLAGS = @("-mlongcalls")
    $LIBS = @("-lm", "-lgcc")
}

# Source, module name, exported table, and whether the slot exists on the
# S3 boards.
$MODULES = @(
    @{ Src = "spectrum_lora.cpp";   Name = "spectrum.loraproto";   Ops = "loraproto_ops";   S3 = $true  },
    @{ Src = "spectrum_ble.cpp";    Name = "spectrum.bleproto";    Ops = "bleproto_ops";    S3 = $true  },
    @{ Src = "spectrum_wifi.cpp";   Name = "spectrum.wifiproto";   Ops = "wifiproto_ops";   S3 = $true  },
    @{ Src = "spectrum_cc1101.cpp"; Name = "spectrum.cc1101proto"; Ops = "cc1101proto_ops"; S3 = $false },
    @{ Src = "spectrum_nrf24.cpp";  Name = "spectrum.nrf24proto";  Ops = "nrf24proto_ops";  S3 = $false },
    @{ Src = "spectrum_nfc.cpp";    Name = "spectrum.nfcproto";    Ops = "nfcproto_ops";    S3 = $false }
)

$FLAGS = @(
    "-shared", "-fPIC", "-fno-common", "-Os"
) + $ARCH_CFLAGS + @(
    "-ffunction-sections", "-fdata-sections",
    "-fno-rtti", "-fno-exceptions", "-std=gnu++17",
    "-I.",
    "-I..\..\src\radio",
    "-I..\..\lib\lua",
    "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc"
)

# The names proto_exports[] gives a protocol module (src/elf_host.cpp).
# Ordinal keys: mangled names are case-sensitive.
$hostSrc = Get-Content (Join-Path $PSScriptRoot "..\..\src\elf_host.cpp") -Raw
$tbl = [regex]::Match($hostSrc, 'proto_exports\[\]\s*=\s*\{(.*?)\n\};', 'Singleline')
if (-not $tbl.Success) {
    Write-Host "ERROR: could not parse proto_exports[] from src/elf_host.cpp"
    exit 1
}
$tblBody = $tbl.Groups[1].Value
if ($Arch -ne "rv32") {
    $tblBody = [regex]::Replace($tblBody, '#if defined\(__riscv\).*?#endif', '', 'Singleline')
}
$exported = New-Object System.Collections.Hashtable ([System.StringComparer]::Ordinal)
foreach ($em in [regex]::Matches($tblBody, '\{\s*"([^"]+)"')) {
    $exported[$em.Groups[1].Value] = $true
}

$built = @()
foreach ($m in $MODULES) {
    Write-Host ""
    if ($Arch -ne "rv32" -and -not $m.S3) {
        Write-Host "  skip $($m.Name): its slot exists on the T-Display P4 only (-Arch rv32)"
        continue
    }
    if (-not (Test-Path $m.Src)) {
        Write-Host "  skip $($m.Name): $($m.Src) does not exist"
        continue
    }
    $out = Join-Path $OUT_DIR "$($m.Name)$ARCH_EXT"
    Write-Host "  CXX  $($m.Src) -> $out"
    & $CXX @FLAGS -o $out $m.Src @LIBS
    if ($LASTEXITCODE -ne 0) {
        Write-Host "Compilation failed!"
        exit 1
    }
    if ($ABI_VERSION -ne $null) { Set-ElfAbiVersion $out $ABI_VERSION }
    $size = (Get-Item $out).Length
    Write-Host "Success: $out ($([math]::Round($size / 1KB)) KB)"

    # UND audit, against the table parsed above.
    $missing = @()
    Write-Host "Undefined symbols (checked against proto_exports[], src/elf_host.cpp):"
    # -W: without it readelf truncates long names, which would false-fail the
    # table lookup.
    & $READELF -W --dyn-syms $out | Select-String "\bUND\b" | ForEach-Object {
        $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
        $sym = $parts[$parts.Length - 1]
        if ($sym -and $sym -ne "UND" -and $sym -ne "Name") {
            if ($exported.ContainsKey($sym)) {
                Write-Host "  $sym"
            } else {
                Write-Host "  $sym   <-- NOT IN proto_exports[]"
                $missing += $sym
            }
        }
    }
    if ($missing.Count -gt 0) {
        Write-Host ""
        Write-Host "ERROR: $($missing.Count) symbol(s) missing from proto_exports[] - $out WILL fail to load:"
        $missing | ForEach-Object { Write-Host "  $_" }
        exit 1
    }
    Write-Host "UND audit: all resolved by proto_exports[]"

    $ops = & $READELF -W --dyn-syms $out | Select-String " $($m.Ops)$"
    if ($ops) {
        Write-Host "$($m.Ops) export: OK"
    } else {
        Write-Host "ERROR: $($m.Ops) is NOT exported by $out!"
        exit 1
    }
    $built += $out
}

Write-Host ""
Write-Host "Built: $($built -join ', ')"
Write-Host "Device pickup (README.md): each file into its slot's folder on the internal drive,"
Write-Host "  L:/meshpunk/<slot>_protos/spectrum/ (lora_protos, ble_protos, wifi_protos,"
Write-Host "  cc1101_protos, nrf24_protos, nfc_protos); the LoRa file may also go to"
Write-Host "  S:/meshpunk/lora_protos/spectrum/ on the card."
