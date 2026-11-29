# module_abi.ps1 — dot-sourced by the modules' build.ps1 scripts.
#
# The firmware's ELF loader (lib/elf_loader/elf_loader.c) loads an Xtensa
# module only when e_ident[EI_ABIVERSION] is 5, the C-library generation of
# the ESP-IDF 5 builds (GCC 14.2.0: 64-bit time_t, uint32_t = unsigned long);
# the linker writes 0. Set-ElfAbiVersion writes that byte after the link.

$XTENSA_ABI_IDF5 = 5

# The IDF 5 Xtensa toolchain, the one the s3/ firmware project builds with
# (PlatformIO package toolchain-xtensa-esp-elf 14.2.0, per-chip wrappers).
$XTENSA_IDF5_BIN = "$env:USERPROFILE\.platformio\packages\toolchain-xtensa-esp-elf\bin"

# The names a module can import from one export table (host_exports,
# proto_exports, driver_exports in src/elf_host.cpp; plugin_exports in
# src/plugin/plugin.cpp: -Source, relative to the repo root): its plain
# { "name", ... } entries. $Arch is the caller's -Arch; every build links the
# same names (the tables spell uint32_t as unsigned long, 'm'). Returns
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
