$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$NdkBin = 'D:\DSH\Tools\toolchains\android-ndk-r27c\toolchains\llvm\prebuilt\windows-x86_64\bin'
$Clang = Join-Path $NdkBin 'aarch64-linux-android34-clang.cmd'
$ClangPP = Join-Path $NdkBin 'aarch64-linux-android34-clang++.cmd'
$ReadElf = Join-Path $NdkBin 'llvm-readelf.exe'

$BuildTmp = Join-Path $Root 'build\tmp'
$ModDir = Join-Path $Root 'module'
$DistDir = Join-Path $Root 'dist'
$ZipPath = Join-Path $DistDir 'GameSpeakerDolby-v1.3.0-ksu.zip'

New-Item -ItemType Directory -Force -Path $BuildTmp | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $ModDir 'bin') | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $ModDir 'zn\lib64') | Out-Null
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null

$env:TEMP = $BuildTmp
$env:TMP = $BuildTmp

Write-Host '[1/5] Building acdb_fast_patcher...'
& $Clang -O2 -Wall -Wextra -fstack-protector-strong `
    -o (Join-Path $ModDir 'bin\acdb_fast_patcher') `
    (Join-Path $Root 'native\acdb_fast_patcher.c')
if ($LASTEXITCODE -ne 0) { throw 'Failed to build acdb_fast_patcher' }

Write-Host '[2/5] Building libfastdolby_hal_zn.so...'
& $ClangPP -std=c++17 -shared -fPIC -O2 -Wall -Wextra -fstack-protector-strong `
    -static-libstdc++ '-Wl,-z,relro,-z,now' `
    -o (Join-Path $ModDir 'zn\lib64\libfastdolby_hal_zn.so') `
    (Join-Path $Root 'native\fastdolby_hal_zn.cpp') `
    -llog
if ($LASTEXITCODE -ne 0) { throw 'Failed to build libfastdolby_hal_zn.so' }

$znCheck = & $ReadElf -s -W (Join-Path $ModDir 'zn\lib64\libfastdolby_hal_zn.so') | Select-String 'zn_module'
if (-not $znCheck) { throw 'Missing zn_module export in libfastdolby_hal_zn.so' }

Write-Host '[3/5] Building fastdolbyd...'
& $ClangPP -std=c++17 -O2 -Wall -Wextra -fstack-protector-strong `
    -static-libstdc++ '-Wl,-z,relro,-z,now' `
    -o (Join-Path $ModDir 'bin\fastdolbyd') `
    (Join-Path $Root 'native\fastdolbyd.cpp') `
    -lbinder_ndk -ldl -llog
if ($LASTEXITCODE -ne 0) { throw 'Failed to build fastdolbyd' }

Write-Host '[4/5] Checking WebUI JS syntax and DOM references...'
$NodeExe = $null
$nodeCmd = Get-Command node -ErrorAction SilentlyContinue
if ($nodeCmd) {
    $NodeExe = $nodeCmd.Source
} else {
    $nodeFallback = 'C:\Users\Bronya\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\node\bin\node.exe'
    if (Test-Path $nodeFallback) { $NodeExe = $nodeFallback }
}
if (-not $NodeExe) { throw 'node executable not found for WebUI checks' }

& $NodeExe --check (Join-Path $ModDir 'webroot\app.js')
if ($LASTEXITCODE -ne 0) { throw 'WebUI app.js syntax check failed' }

& $NodeExe (Join-Path $Root 'tests\test_webui_dom.js')
if ($LASTEXITCODE -ne 0) { throw 'WebUI DOM check failed' }

Write-Host '[5/5] Packaging KernelSU module zip (LF line endings check)...'
if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }

# Use Python zipfile to guarantee POSIX forward slashes in archive entries.
@'
import os, sys, zipfile
mod_dir, zip_path = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    for base, _, files in os.walk(mod_dir):
        for fn in sorted(files):
            full = os.path.join(base, fn)
            rel = os.path.relpath(full, mod_dir).replace(os.sep, "/")
            data = open(full, "rb").read()
            if fn.endswith((".sh", ".prop", ".txt", ".rule")):
                data = data.replace(b"\r\n", b"\n")
            zi = zipfile.ZipInfo(rel)
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = (0o100755 if (fn.endswith(".sh") or rel.startswith("bin/")) else 0o100644) << 16
            zf.writestr(zi, data)
'@ | python - $ModDir $ZipPath
if ($LASTEXITCODE -ne 0) { throw 'Failed to create zip archive' }

Write-Host ('Done: ' + $ZipPath)
Get-Item $ZipPath | Select-Object Name, Length
