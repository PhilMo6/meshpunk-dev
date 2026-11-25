# module_abi.ps1 — dot-sourced by the modules' build.ps1 scripts.
#
# The firmware's ELF loader (lib/elf_loader/elf_loader.c) loads an Xtensa
# module only when e_ident[EI_ABIVERSION] matches the C-library generation
# the firmware was built with: 0 (what the linker writes) for the Arduino 2
# builds (ESP-IDF 4.4, GCC 8.4.0: 32-bit time_t, uint32_t = unsigned int),
# 5 for the ESP-IDF 5 builds (GCC 14.2.0: 64-bit time_t, uint32_t =
# unsigned long). Set-ElfAbiVersion writes that byte after the link.

$XTENSA_ABI_IDF5 = 5

# The IDF 5 Xtensa toolchain, the one the s3/ firmware project builds with
# (PlatformIO package toolchain-xtensa-esp-elf 14.2.0, per-chip wrappers).
$XTENSA_IDF5_BIN = "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp-elf\bin"

# The names a module can import from one export table (host_exports,
# proto_exports, driver_exports in src/elf_host.cpp; audioplug_exports in
# src/audio/audio_plugin.cpp: -Source, relative to the repo root) as the
# firmware of -Arch links them: the plain { "name", ... } entries and, of
# each U32_MANGLED("j", "m") entry, the spelling that firmware's toolchain
# gives uint32_t ('j' with the Arduino 2 toolchain GCC 8.4.0 for Xtensa =
# -Arch s3, 'm' with the IDF 5 toolchains = -Arch s3idf5 and rv32). Returns
# $null when the table is not found.
function Get-ExportNames([string]$Table, [string]$Arch, [string]$Source = "src\elf_host.cpp") {
    $hostSrc = Get-Content (Join-Path $PSScriptRoot "..\$Source") -Raw
    $tbl = [regex]::Match($hostSrc, "$Table\[\]\s*=\s*\{(.*?)\n\};", 'Singleline')
    if (-not $tbl.Success) { return $null }
    # Ordinal keys: mangled names are case-sensitive (a plain @{} is not).
    $names = New-Object System.Collections.Hashtable ([System.StringComparer]::Ordinal)
    foreach ($em in [regex]::Matches($tbl.Groups[1].Value, '\{\s*"([^"]+)"')) {
        $names[$em.Groups[1].Value] = $true
    }
    $grp = if ($Arch -eq "s3") { 1 } else { 2 }
    foreach ($em in [regex]::Matches($tbl.Groups[1].Value, 'U32_MANGLED\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\)')) {
        $names[$em.Groups[$grp].Value] = $true
    }
    return $names
}

function Set-ElfAbiVersion([string]$Path, [byte]$Version) {
    $full = (Resolve-Path $Path).Path
    $bytes = [System.IO.File]::ReadAllBytes($full)
    if ($bytes.Length -lt 20 -or $bytes[0] -ne 0x7F -or $bytes[1] -ne 0x45 -or
        $bytes[2] -ne 0x4C -or $bytes[3] -ne 0x46) {
        throw "$Path is not an ELF file"
    }
    $machine = [BitConverter]::ToUInt16($bytes, 18)
    if ($machine -ne 94) {
        throw "$Path is not an Xtensa ELF (e_machine $machine)"
    }
    $bytes[8] = $Version   # e_ident[EI_ABIVERSION]
    [System.IO.File]::WriteAllBytes($full, $bytes)
    Write-Host "ABI version $Version written to $Path"
}
