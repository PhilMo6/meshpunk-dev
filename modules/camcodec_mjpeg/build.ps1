# Build mjpeg.camcodec.elf: the S3 boards' decoder for a USB camera's MJPEG
# frames (src/camera/camcodec_abi.h), a file of the webcam driver's package
# (usb_drivers/uvc/). ESP-IDF 5 S3 firmware only: the IDF 5 Xtensa toolchain
# (GCC 14.2.0) and ABI version 5 in e_ident[EI_ABIVERSION] (../module_abi.ps1).
# The T-Display P4 decodes with its hardware and has no codec module.
#
# The decoder is Espressif's esp_new_jpeg, which ships as a prebuilt library
# only: the copy the S3 firmware project's component manager holds
# (s3/managed_components/espressif__esp_new_jpeg, 1.0.2 by s3/dependencies.lock;
# NOTICE). It is built for a static firmware link, and two things stop a
# shared link of it as it is:
#  - its tables of function pointers are in read-only .rodata sections, and
#    the Xtensa linker refuses a dynamic relocation there ("dangerous
#    relocation: dynamic relocation in read-only section"): objcopy marks
#    those sections writable data in a copy of the library's objects;
#  - its assembly's literals must lie before the code that reads them:
#    camcodec.ld places them.
# --exclude-libs ALL keeps the library's symbols out of the module's export
# list, so only the decoder members that codec.c reaches are linked and the
# one export is camcodec_ops. The UND audit must show only names in
# camcodec_exports[] (src/camera/cam_usb_s3.cpp).
# The build is published to the Dev catalog repo (meshpunk-apps-dev beside
# this repo): the webcam driver's package, drivers/uvc, and the module-src
# mirror, module-src/mjpeg.

Set-Location $PSScriptRoot
. (Join-Path $PSScriptRoot "..\module_abi.ps1")

$repo    = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$CC      = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-gcc.exe"
$READELF = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-readelf.exe"
$AR      = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-ar.exe"
$OBJCOPY = "$XTENSA_IDF5_BIN\xtensa-esp32s3-elf-objcopy.exe"
$jpeg    = "$repo\s3\managed_components\espressif__esp_new_jpeg"
$lib     = "$jpeg\lib\esp32s3\libesp_new_jpeg.a"
if (-not (Test-Path $lib)) {
    Write-Host "ERROR: $lib is not there (build the s3 firmware project once: its component manager fetches it)"
    exit 1
}
$ver = (Select-String -Path "$jpeg\idf_component.yml" -Pattern "^version:\s*(\S+)").Matches[0].Groups[1].Value
Write-Host "esp_new_jpeg $ver"

$OUT = "idf5\mjpeg.camcodec.elf"
if (-not (Test-Path "idf5")) { New-Item -ItemType Directory "idf5" | Out-Null }

# The library's objects, their .rodata sections marked writable.
$objdir = Join-Path $PSScriptRoot "build\libobj"
if (Test-Path $objdir) { Remove-Item -Recurse -Force $objdir }
New-Item -ItemType Directory $objdir | Out-Null
Set-Location $objdir
& $AR x $lib
if ($LASTEXITCODE -ne 0) { Write-Host "ERROR: ar x failed"; exit 1 }
$objs = Get-ChildItem $objdir -File
foreach ($o in $objs) {
    & $OBJCOPY --set-section-flags ".rodata*=alloc,load,data,contents" $o.FullName
    if ($LASTEXITCODE -ne 0) { Write-Host "ERROR: objcopy failed on $($o.Name)"; exit 1 }
}
$modlib = Join-Path $PSScriptRoot "build\libjpeg_mod.a"
if (Test-Path $modlib) { Remove-Item $modlib }
& $AR rcs $modlib @($objs | ForEach-Object { $_.FullName })
if ($LASTEXITCODE -ne 0) { Write-Host "ERROR: ar rcs failed"; exit 1 }
Set-Location $PSScriptRoot

$FLAGS = @(
    "-shared", "-fPIC", "-fno-common", "-O2", "-mlongcalls",
    "-ffunction-sections", "-fdata-sections", "-std=gnu11", "-Wall",
    "-fvisibility=hidden",
    "-I$jpeg\include",
    "-nostartfiles", "-nodefaultlibs", "-nostdlib",
    "-Wl,--gc-sections",
    "-Wl,--no-relax",
    "-Wl,-z,nocombreloc",
    "-Wl,--exclude-libs,ALL",
    "-Wl,--strip-debug",
    "-Wl,-T,$PSScriptRoot\camcodec.ld",
    "-Wl,-Map=$PSScriptRoot\build\mjpeg.map"
)

Write-Host "  CC   codec.c + esp_new_jpeg -> $OUT"
& $CC @FLAGS -o $OUT "codec.c" $modlib "-lgcc"
if ($LASTEXITCODE -ne 0) {
    Write-Host "Build failed!"
    exit 1
}
Set-ElfAbiVersion $OUT $XTENSA_ABI_IDF5
Write-Host "Success: $OUT ($((Get-Item $OUT).Length) bytes)"

Write-Host ""
Write-Host "Undefined symbols (each must be in camcodec_exports[], src/camera/cam_usb_s3.cpp):"
$exported = Get-ExportNames "camcodec_exports" "s3idf5" "src\camera\cam_usb_s3.cpp"
if ($exported -eq $null) { Write-Host "ERROR: camcodec_exports[] not found"; exit 1 }
$missing = @()
& $READELF -W --dyn-syms $OUT | Select-String "\bUND\b" | ForEach-Object {
    $parts = ($_ -replace '\s+', ' ').Trim().Split(' ')
    $sym = $parts[$parts.Length - 1]
    if ($sym -and $sym -ne "UND" -and $sym -ne "Name") {
        if (-not $exported.ContainsKey($sym)) {
            Write-Host "  $sym   <-- NOT IN camcodec_exports[]"
            $missing += $sym
        } else {
            Write-Host "  $sym"
        }
    }
}
if ($missing.Count -gt 0) {
    Write-Host "ERROR: $($missing.Count) symbol(s) missing from camcodec_exports[] - the codec WILL fail to load"
    exit 1
}

Write-Host ""
$ops = & $READELF --dyn-syms $OUT | Select-String " camcodec_ops$"
if ($ops) {
    Write-Host "camcodec_ops export: OK"
} else {
    Write-Host "ERROR: camcodec_ops is NOT exported!"
    exit 1
}
$globals = (& $READELF -W --dyn-syms $OUT | Select-String "GLOBAL|WEAK" | Select-String -NotMatch "\bUND\b").Count
Write-Host "exported symbols: $globals"

Write-Host ""
Write-Host "Memory image (PSRAM, held while a USB camera session is open):"
& $READELF -W -l $OUT | Select-String "LOAD"

$name = Split-Path -Leaf $OUT
$apps = Join-Path $PSScriptRoot "..\..\..\meshpunk-apps-dev"
if (Test-Path $apps) {
    $pkg = Join-Path $apps "drivers\uvc"
    $src = Join-Path $apps "module-src\mjpeg"
    foreach ($d in @($pkg, $src, (Join-Path $src "idf5"))) {
        if (-not (Test-Path $d)) { New-Item -ItemType Directory $d | Out-Null }
    }
    Copy-Item $OUT (Join-Path $pkg $name) -Force
    foreach ($f in @("codec.c", "camcodec.ld", "build.ps1", "NOTICE", "LICENSE-esp_new_jpeg")) {
        Copy-Item $f (Join-Path $src $f) -Force
    }
    Copy-Item $OUT (Join-Path $src "idf5\$name") -Force
    Write-Host ""
    Write-Host "Published $name to drivers\uvc and module-src\mjpeg"
}
