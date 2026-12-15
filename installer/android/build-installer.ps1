# Packages the installer APK (public: no game code or data inside).
# Run from the repository root:
#   powershell -File installer/android/build-installer.ps1 [-Package org.nwiirecomp.mkwii.installer]
# Inputs (build them first, see README "Compilar desde el código"):
#   -RuntimeBuild  split build of a fresh export (libnwiiruntime.so, SDL2)
#   -Toolchain     installer/toolchain/pack_toolchain.py output for that runtime
#   -Tools         nWiiRecomp standalone Android build (libnwiitools.so)
#   -Native        installer/native Android build (libnwinstaller.so)
param(
    [string]$RuntimeBuild = 'build-android-inst',
    [string]$Toolchain = 'build-android-tc-inst',
    [string]$Tools = 'build-android-tools',
    [string]$Native = 'build-android-installer',
    [string]$Stage = 'build-android-instapk',
    # Package name; empty keeps the manifest's org.nwiirecomp.mkwii.
    [string]$Package = '',
    [string]$SdkDirectory = "$env:LOCALAPPDATA/Android/Sdk"
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../..").Path
Set-Location $root
$strip = "$SdkDirectory/ndk/29.0.14206865/toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-strip.exe"

& python installer/android/stage_assets.py $root $Stage
if ($LASTEXITCODE -ne 0) { throw 'stage_assets failed' }
$libs = Join-Path $Stage 'libs'
New-Item -ItemType Directory -Force -Path $libs | Out-Null
foreach ($lib in @("$Tools/libnwiitools.so", "$Native/libnwinstaller.so")) {
    $out = Join-Path $libs (Split-Path $lib -Leaf)
    & $strip --strip-unneeded -o $out $lib
    if ($LASTEXITCODE -ne 0) { throw "strip $lib failed" }
}
& $strip --strip-unneeded "$RuntimeBuild/libnwiiruntime.so"
if ($LASTEXITCODE -ne 0) { throw 'strip runtime failed' }

$params = @{
    BuildDirectory = $RuntimeBuild; SdlSource = "$root/build-android-rel/_deps/sdl2-src"; SdkDirectory = $SdkDirectory
    NoGameLibrary = $true; Toolchain = $Toolchain
    ExtraLibraries = @("$libs/libnwiitools.so", "$libs/libnwinstaller.so")
    Manifest = "$root/installer/android/AndroidManifest.xml"
    JavaDirectories = @("$root/installer/android/java")
    ResDirectories = @("$root/android/res", "$root/installer/android/res")
    AssetDirectories = @("$root/$Stage/assets")
    ApkName = 'nwii-installer-debug.apk'
}
if ($Package) { $params.RenamePackage = $Package }
& "$root/android/package-debug.ps1" @params
Get-Item "$RuntimeBuild/nwii-installer-debug.apk" | Select-Object FullName, Length
