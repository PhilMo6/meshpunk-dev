# Build the Web Remote plugin (webremote.cpp):
#   -Variant s3idf5 (default)  idf5\webremote.plugin.elf    (ESP32-S3 boards, IDF 5)
#   -Variant rv32              webremote.plugin.rv32.elf    (T-Display P4)
# C++ settings as modules/stt/build.ps1. Headers: src/plugin (the host
# contract), src/hid (hid_kbd.h, the keyboard translation) and this folder
# (wr_crypto.h). The export audit checks every undefined symbol against
# src/plugin/plugin.cpp's plugin_exports[].
param(
    [ValidateSet("s3idf5", "rv32")]
    [string]$Variant = "s3idf5"
)

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $here
$tree = Resolve-Path (Join-Path $here "..\..")
. (Join-Path $here "..\module_abi.ps1")

if ($Variant -eq "rv32") {
    $toolchain = "$env:USERPROFILE\.platformio\packages\toolchain-riscv32-esp\bin"
    $CXX     = "$toolchain\riscv32-esp-elf-g++.exe"
    $READELF = "$toolchain\riscv32-esp-elf-readelf.exe"
    $ARCH    = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mno-relax")
    $ARCH_LD = @("-Wl,--no-relax")
    $LIBS    = @()
    $OUT     = "webremote.plugin.rv32.elf"
} else {
    if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }
    $CXX     = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-g++.exe"
    $READELF = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-readelf.exe"
    $ARCH    = @("-mlongcalls")
    $ARCH_LD = @()
    $LIBS    = @("-lgcc")
    $OUT     = "idf5\webremote.plugin.elf"
}

$CXXFLAGS = $ARCH + @(
    "-fPIC", "-fno-common", "-O2",
    "-ffunction-sections", "-fdata-sections",
    "-fvisibility=hidden", "-fstack-usage", "-Wall",
    "-std=gnu++17", "-fno-rtti", "-fno-exceptions",
    "-fno-threadsafe-statics", "-fno-use-cxa-atexit",
    "-fvisibility-inlines-hidden",
    "-I", (Join-Path $tree "src\plugin"),
    "-I", (Join-Path $tree "src\hid"),
    "-I", $here
)
$LDFLAGS = @(
    "-shared", "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc",
    "-Wl,-Bsymbolic"
) + $ARCH_LD

Write-Host "  CXX  webremote.cpp -> $OUT"
& $CXX @CXXFLAGS @LDFLAGS -o $OUT "webremote.cpp" @LIBS
if ($LASTEXITCODE -ne 0) {
    Write-Host "Build failed!"
    exit 1
}
if ($Variant -eq "s3idf5") { Set-ElfAbiVersion $OUT $XTENSA_ABI_IDF5 }
Write-Host "Success: $OUT ($((Get-Item $OUT).Length) bytes)"

Write-Host "Undefined symbols (each must be in plugin_exports[]):"
$exported = Get-ExportNames "plugin_exports" $Variant "src\plugin\plugin.cpp"
if ($exported -eq $null) { Write-Host "ERROR: plugin_exports[] not found"; exit 1 }
$missing = 0
& $READELF -W --dyn-syms $OUT | Select-String "\bUND\b" | ForEach-Object {
    $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
    $sym = $parts[$parts.Length - 1]
    if ($sym -and $sym -ne "UND" -and $sym -ne "Name") {
        if (-not $exported.ContainsKey($sym)) { Write-Host "  $sym   <-- NOT IN plugin_exports[]"; $missing++ }
        else { Write-Host "  $sym" }
    }
}
if ($missing -gt 0) { Write-Host "ERROR: $missing symbol(s) not exported"; exit 1 }
$ops = & $READELF --dyn-syms $OUT | Select-String " plugin_ops$"
if ($ops) { Write-Host "plugin_ops export: OK" } else { Write-Host "ERROR: plugin_ops is NOT exported!"; exit 1 }

# The compile-and-link run writes its frame sizes beside the output
# ("<output>-webremote.su").
Write-Host "Largest stack frames (-fstack-usage):"
$su = Get-ChildItem -Path (Split-Path -Parent (Join-Path $here $OUT)) -Filter "*.su"
$su | ForEach-Object { Get-Content $_.FullName } |
    ForEach-Object { $p = $_ -split "`t"; [PSCustomObject]@{ fn = $p[0]; bytes = [int]$p[1] } } |
    Sort-Object bytes -Descending | Select-Object -First 8 | ForEach-Object { Write-Host ("  {0,6}  {1}" -f $_.bytes, $_.fn) }
$su | Remove-Item -Force
