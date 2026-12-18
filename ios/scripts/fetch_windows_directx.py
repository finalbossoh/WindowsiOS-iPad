#!/usr/bin/env python3
"""Stage the iOS DirectX runtime and signed ARM64X guest driver from pinned releases.

No Windows driver is installed on the build computer. The driver is placed on a
guest ISO and a bundled read-only NVMe recovery disk.
"""
from pathlib import Path, PurePosixPath
import argparse
import hashlib
import io
import json
import plistlib
import shutil
import stat
import struct
import tempfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[2]
IPA_URL = 'https://github.com/utmapp/UTM/releases/download/v5.0.9-2/UTM.ipa'
IPA_SHA = '81a01267b5785e10e868e6ad8a471efa66e267fb8f189fd971c6511a48bcc0c5'
DRIVER_URL = 'https://github.com/utmapp/viogpu-wddm/releases/download/v0.6/viogpu3d-arm64x-signed.zip'
DRIVER_SHA = '723131a1d0a8b7f01037b7efe3b6ac7b90f034734460885fba0edd7d8c75425f'
FRAMEWORKS = ['virglrenderer.1', 'epoxy.0', 'vulkan.1', 'dxmt-native', 'EGL', 'GLESv2']
OUT = ROOT / 'ios/deps/windows-directx'
ISO = ROOT / 'build/windows-directx/WindowsiOS-DirectX-ARM64.iso'
TOOLS_DISK = OUT / 'WindowsiOS-Tools.img'
LEGAL = OUT / 'legal'
LICENSES = {
    'virglrenderer': 'https://raw.githubusercontent.com/utmapp/virglrenderer/dd0652b13e589c4c124ea79123a3adcd85173f4f/COPYING',
    'DXMT': 'https://raw.githubusercontent.com/utmapp/dxmt/1fe2e752c98207518a99c9322482f63ebb9f0232/LICENSE',
    'DXMT-Original': 'https://raw.githubusercontent.com/utmapp/dxmt/1fe2e752c98207518a99c9322482f63ebb9f0232/LICENSE.OLD',
    'libepoxy': 'https://raw.githubusercontent.com/utmapp/libepoxy/bf98587477fe68d07b93319ece7b40a7d0e2eabe/COPYING',
    'Vulkan-Loader': 'https://raw.githubusercontent.com/osy/Vulkan-Loader/6df86907be582927507637f3f6003ea58bc34517/LICENSE.txt',
    'ANGLE': 'https://raw.githubusercontent.com/utmapp/WebKit/ed78ab6e1a37f4f11583a0bd038f22ec91f3ff10/Source/ThirdParty/ANGLE/LICENSE',
    'LLVM': 'https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-15.0.7/llvm/LICENSE.TXT',
}

def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()

def acquire(url, expected, cached, supplied):
    path = Path(supplied) if supplied else cached
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        part = path.with_suffix(path.suffix + '.part')
        print('Downloading ' + url, flush=True)
        urllib.request.urlretrieve(url, part)
        if digest(part) != expected:
            part.unlink()
            raise RuntimeError('Checksum mismatch: ' + url)
        part.replace(path)
    if digest(path) != expected:
        raise RuntimeError('Checksum mismatch: ' + str(path))
    return path

def safe_member(info):
    p = PurePosixPath(info.filename)
    if p.is_absolute() or '..' in p.parts or '\\' in info.filename or stat.S_ISLNK(info.external_attr >> 16):
        raise RuntimeError('Unsafe archive member: ' + info.filename)
    return p

def write_tools_disk(contents):
    from pyfatfs.PyFat import PyFat
    from pyfatfs.PyFatFS import PyFatFS

    sector_size = 512
    first_sector = 2048
    volume_size = 32 * 1024 * 1024
    with tempfile.TemporaryDirectory(dir=OUT) as work:
        volume = Path(work) / 'tools.fat'
        volume.touch()
        fat = PyFat()
        fat.mkfs(str(volume), fat_type=PyFat.FAT_TYPE_FAT16, size=volume_size,
                 sector_size=sector_size, label='WINIOSHELP', volume_id=0x57494f53)
        fat.close()
        with PyFatFS(str(volume)) as fs:
            for path, data in sorted(contents.items(), key=lambda entry: str(entry[0])):
                if path.parent != PurePosixPath('/'):
                    fs.makedirs(str(path.parent), recreate=True)
                fs.writebytes(str(path), data)
        with volume.open('r+b') as file:
            file.seek(28)  # FAT BPB_HiddSec: sectors preceding this partition.
            file.write(struct.pack('<I', first_sector))

        prefix = bytearray(first_sector * sector_size)
        struct.pack_into('<I', prefix, 440, 0x57494f53)  # Unique MBR disk signature.
        struct.pack_into('<B3sB3sII', prefix, 446, 0, b'\xfe\xff\xff', 0x0e,
                         b'\xfe\xff\xff', first_sector, volume_size // sector_size)
        prefix[510:512] = b'\x55\xaa'
        part = Path(work) / 'tools.img'
        with part.open('wb') as disk, volume.open('rb') as source:
            disk.write(prefix)
            shutil.copyfileobj(source, disk)
        # Verify long filenames and the original signed package bytes on the
        # partition that will be mounted by Windows.
        with PyFatFS(str(part), offset=len(prefix), read_only=True) as fs:
            for path, data in contents.items():
                if fs.readbytes(str(path)) != data:
                    raise RuntimeError('Invalid recovery disk file: ' + str(path))
        part.replace(TOOLS_DISK)

def batch_file(text):
    return text.replace('\n', '\r\n').encode('ascii')

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ipa', help='Use an already downloaded, checksum-matching UTM IPA')
    parser.add_argument('--driver-archive', help='Use an already downloaded, checksum-matching driver ZIP')
    parser.add_argument('--probe', help='Optional compiled x64/ARM64 Verify-DirectX.exe for the guest ISO')
    args = parser.parse_args()
    probe = Path(args.probe) if args.probe else ROOT / 'build/windows-directx/Verify-DirectX.exe'
    probe_sha = digest(probe) if probe.exists() else None
    recipe_sha = hashlib.sha256(Path(__file__).read_bytes() +
        (ROOT / 'ios/scripts/windows_directx_requirements.txt').read_bytes() +
        (ROOT / 'tools/windows_directx_smoke.c').read_bytes() +
        (ROOT / 'LICENSE').read_bytes()).hexdigest()
    manifest = OUT / 'manifest.json'
    if manifest.exists():
        old = json.loads(manifest.read_text())
        if old.get('ipa_sha256') == IPA_SHA and old.get('driver_sha256') == DRIVER_SHA and old.get('frameworks') == FRAMEWORKS and old.get('recipe_sha256') == recipe_sha and old.get('probe_sha256') == probe_sha and all(
            (ROOT / p).is_file() and digest(ROOT / p) == sha for p, sha in old.get('files', {}).items()
        ) and old.get('files'):
            print('DirectX runtime and ARM64X guest driver are already verified.')
            return
    try:
        import pycdlib
    except ImportError as e:
        raise SystemExit('Install the build dependency with: python3 -m pip install -r ios/scripts/windows_directx_requirements.txt') from e
    cache = ROOT / 'build/windows-directx'
    cache.mkdir(parents=True, exist_ok=True)
    ipa = acquire(IPA_URL, IPA_SHA, cache / 'UTM-v5.0.9-2.ipa', args.ipa)
    driver = acquire(DRIVER_URL, DRIVER_SHA, cache / 'viogpu3d-arm64x-v0.6.zip', args.driver_archive)
    OUT.mkdir(parents=True, exist_ok=True)
    LEGAL.mkdir(parents=True, exist_ok=True)
    tracked = []
    with zipfile.ZipFile(ipa) as archive:
        for framework in FRAMEWORKS:
            prefix = 'Payload/UTM.app/Frameworks/' + framework + '.framework/'
            members = [i for i in archive.infolist() if i.filename.startswith(prefix) and not i.is_dir()]
            if not any(i.filename == prefix + framework for i in members):
                raise RuntimeError('Missing framework in pinned IPA: ' + framework)
            for item in members:
                safe_member(item)
                relative = item.filename[len(prefix):]
                if relative.startswith('_CodeSignature/'):
                    continue  # Xcode/package_ipa re-signs the copied frameworks.
                dst = OUT / (framework + '.framework') / relative
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(archive.read(item))
                if relative == framework:
                    dst.chmod(dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
                tracked.append(dst)
        license_file = LEGAL / 'UTM-DirectX-Licenses.plist'
        license_file.write_bytes(archive.read('Payload/UTM.app/Settings.bundle/License.plist'))
        tracked.append(license_file)
        specs = plistlib.loads(license_file.read_bytes()).get('PreferenceSpecifiers', [])
        text_license = LEGAL / 'DirectX-Upstream-License-Texts.txt'
        text_license.write_text('\n\n'.join(s.get('FooterText', '') for s in specs), encoding='utf8')
        tracked.append(text_license)
    for name, url in LICENSES.items():
        cached_license = cache / (name + '-LICENSE.txt')
        if not cached_license.exists():
            urllib.request.urlretrieve(url, cached_license)
        dst = LEGAL / ('DirectX-' + name + '-LICENSE.txt')
        dst.write_bytes(cached_license.read_bytes())
        tracked.append(dst)
    # Preserve every signed file, including the catalog. Joliet keeps the exact
    # filenames referenced by the INF (plain ISO9660 aliases are deterministic).
    contents = {}
    with zipfile.ZipFile(driver) as archive:
        for item in archive.infolist():
            path = safe_member(item)
            if item.is_dir():
                continue
            data = archive.read(item)
            if path.suffix.lower() in ['.sys', '.dll']:
                if data[:2] != b'MZ':
                    raise RuntimeError('Invalid driver PE: ' + str(path))
                pe = struct.unpack_from('<I', data, 0x3c)[0]
                machine = struct.unpack_from('<H', data, pe + 4)[0]
                # ARM64X packages also carry x64/EC and x86 user-mode views.
                # The kernel driver itself must always be native ARM64.
                if path.suffix.lower() == '.sys' and machine != 0xaa64:
                    raise RuntimeError('A non-ARM64 kernel driver was found: ' + str(path))
                if machine not in [0xaa64, 0xa64e, 0xa641, 0x8664, 0x14c]:
                    raise RuntimeError('Unexpected PE architecture: ' + str(path))
            contents[PurePosixPath('/Driver') / path] = data
    if not any(p.name.lower() == 'viogpu3d.inf' for p in contents):
        raise RuntimeError('The ARM64X 3D driver INF is missing.')
    install = r'''#Requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'
if ([System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture -ne 'Arm64') {
    throw 'This driver package requires Windows 11 ARM64.'
}
$driverInf = Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot 'Driver') -Filter viogpu3d.inf -Recurse | Select-Object -First 1
if (-not $driverInf) { throw 'The signed 3D driver INF is missing.' }
& "$env:SystemRoot\System32\pnputil.exe" /add-driver $driverInf.FullName /install
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 3010) { throw "Driver installation failed: $LASTEXITCODE" }
Write-Host 'Restart Windows, then run dxdiag and check the Display tab.'
'''
    contents[PurePosixPath('/Install-DirectX.ps1')] = install.encode('utf-8-sig')
    contents[PurePosixPath('/Install-GPU.cmd')] = batch_file(r'''@echo off
setlocal
"%SystemRoot%\System32\fltmc.exe" >nul 2>&1
if errorlevel 1 (
    echo Open this file as Administrator, or use Run new task in Task Manager
    echo with the administrative privileges option selected.
    pause
    exit /b 1
)
"%SystemRoot%\System32\pnputil.exe" /add-driver "%~dp0Driver\*.inf" /subdirs /install
set "result=%errorlevel%"
if "%result%"=="0" goto installed
if "%result%"=="3010" goto installed
echo Driver installation failed with code %result%.
pause
exit /b %result%
:installed
echo Restart Windows, then check the Display tab in dxdiag.
pause
''')
    contents[PurePosixPath('/Recover-Desktop.cmd')] = batch_file(r'''@echo off
echo Restart Windows Explorer and its taskbar in this Windows session.
echo Finish any active file copies in Explorer before continuing.
choice /C YN /N /M "Restart Explorer now? [Y/N] "
if not "%errorlevel%"=="1" exit /b
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -Command "$session=(Get-Process -Id $PID).SessionId; Get-Process explorer -ErrorAction SilentlyContinue | Where-Object {$_.SessionId -eq $session} | Stop-Process -Force; Start-Process (Join-Path $env:SystemRoot 'explorer.exe')"
pause
''')
    contents[PurePosixPath('/Fix-Login.cmd')] = batch_file(
        (ROOT / 'tools/windows_login_repair.cmd').read_text(encoding='utf-8'))
    contents[PurePosixPath('/Repair-Shell-Packages.ps1')] = (
        ROOT / 'tools/windows_shell_repair.ps1').read_bytes()
    contents[PurePosixPath('/Repair-Shell-Packages.cmd')] = batch_file(r'''@echo off
echo Run in the affected Windows user session.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0Repair-Shell-Packages.ps1"
pause
''')
    contents[PurePosixPath('/Install-GPU-Offline.cmd')] = batch_file(r'''@echo off
setlocal
reg.exe query HKLM\SYSTEM\CurrentControlSet\Control\MiniNT >nul 2>&1
if errorlevel 1 (
    echo Run this from the Windows Recovery Environment command prompt.
    exit /b 1
)
set "target=%~1"
if not "%target:~1,1%"==":" goto usage
if not "%target:~2%"=="" goto usage
if /i "%target%"=="%SystemDrive%" goto usage
if not exist "%target%\Windows\System32\config\SYSTEM" goto usage
echo Add the signed GPU driver to the offline Windows installation on %target%
set "answer="
set /p "answer=Continue? [Y/N] "
if /i not "%answer%"=="Y" exit /b
dism.exe /Image:%target%\ /Add-Driver /Driver:"%~dp0Driver" /Recurse
exit /b %errorlevel%
:usage
echo Usage: Install-GPU-Offline.cmd D:
echo Replace D: with the drive containing your offline Windows installation.
exit /b 1
''')
    contents[PurePosixPath('/Prepare-External-Disk.cmd')] = batch_file(r'''@echo off
setlocal
"%SystemRoot%\System32\fltmc.exe" >nul 2>&1
if errorlevel 1 (
    echo Run as Administrator.
    pause
    exit /b 1
)
echo This initializes the new, empty WindowsiOS external virtual disk only.
choice /C YN /N /M "Create an NTFS volume on the empty WINIOSEXT disk? [Y/N] "
if not "%errorlevel%"=="1" exit /b 1
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -Command "$ErrorActionPreference='Stop'; try { $d=@(Get-Disk | Where-Object {$_.SerialNumber -and $_.SerialNumber.Trim() -eq 'WINIOSEXT'}); if($d.Count -ne 1 -or $d[0].IsBoot -or $d[0].IsSystem){throw 'The dedicated external disk is not attached.'}; if($d[0].PartitionStyle -ne 'RAW'){throw 'The external disk already contains a partition table. Open Disk Management to manage it.'}; if($d[0].IsOffline){Set-Disk -Number $d[0].Number -IsOffline $false}; Initialize-Disk -Number $d[0].Number -PartitionStyle GPT; $p=New-Partition -DiskNumber $d[0].Number -UseMaximumSize -AssignDriveLetter; $p | Format-Volume -FileSystem NTFS -NewFileSystemLabel 'External' -Confirm:$false; Write-Host 'The external drive is ready.' } catch { Write-Host $_.Exception.Message; exit 1 }"
set "result=%errorlevel%"
pause
exit /b %result%
''')
    contents[PurePosixPath('/Extend-System-Disk.cmd')] = batch_file(r'''@echo off
setlocal
"%SystemRoot%\System32\fltmc.exe" >nul 2>&1
if errorlevel 1 (
    echo Run as Administrator.
    pause
    exit /b 1
)
echo Extend the current Windows system partition into adjacent unallocated space.
choice /C YN /N /M "Extend the WindowsiOS system volume? [Y/N] "
if not "%errorlevel%"=="1" exit /b 1
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -Command "$ErrorActionPreference='Stop'; try { $letter=$env:SystemDrive[0]; $p=Get-Partition -DriveLetter $letter; $d=Get-Disk -Number $p.DiskNumber; if(!$d.SerialNumber -or $d.SerialNumber.Trim() -ne 'WIN11IOS01' -or !$d.IsBoot){throw 'Cannot identify the WindowsiOS boot disk.'}; $size=Get-PartitionSupportedSize -DriveLetter $letter; if($size.SizeMax -gt $p.Size){Resize-Partition -DriveLetter $letter -Size $size.SizeMax -Confirm:$false}; $volume=Get-Volume -DriveLetter $letter; Write-Host ('System volume: {0:N2} GiB' -f ($volume.Size/1GB)); } catch { Write-Host $_.Exception.Message; exit 1 }"
set "result=%errorlevel%"
pause
exit /b %result%
''')
    contents[PurePosixPath('/Verify-DirectX.c')] = (ROOT / 'tools/windows_directx_smoke.c').read_bytes()
    contents[PurePosixPath('/LICENSE-WindowsiOS.txt')] = (ROOT / 'LICENSE').read_bytes()
    if probe.exists():
        contents[PurePosixPath('/Verify-DirectX.exe')] = probe.read_bytes()
    contents[PurePosixPath('/README.txt')] = (
        'WindowsiOS Direct3D 11 (experimental)\r\n'
        'Enable Direct3D 11 in WindowsiOS before starting Windows 11 ARM64.\r\n'
        'Open the WINIOSHELP drive or this CD. Run Install-GPU.cmd as Administrator.\r\n'
        'Alternatively, open an Administrator Command Prompt in the root and run:\r\n'
        '  pnputil /add-driver Driver\\*.inf /subdirs /install\r\n'
        'Restart Windows. In dxdiag, confirm the VirtIO 3D adapter and Direct3D acceleration.\r\n'
        'Run Verify-DirectX.exe when included to test a GPU shader and pixel readback.\r\n'
        'If the desktop or taskbar is missing, open Task Manager (Ctrl+Shift+Esc),\r\n'
        'choose Run new task, browse to WINIOSHELP, and open Recover-Desktop.cmd.\r\n'
        'Fix-Login.cmd limits the initial desktop wait, with a backup and the original app services retained.\r\n'
        'Run it as Administrator, or from Windows Recovery Environment use Fix-Login.cmd D: (actual Windows drive).\r\n'
        'Repair-Shell-Packages.cmd can repair missing XAML dependencies in the affected user session.\r\n'
        'If Windows cannot sign in, start the Windows Recovery Environment Command Prompt.\r\n'
        'Use diskpart, list volume, exit to locate WINIOSHELP and the Windows installation.\r\n'
        'From WINIOSHELP run Install-GPU-Offline.cmd with the Windows drive letter as its argument.\r\n'
        'Run Prepare-External-Disk.cmd as Administrator to initialize a newly attached empty external NVMe disk.\r\n'
        'Run Extend-System-Disk.cmd as Administrator after enlarging the WindowsiOS primary image.\r\n'
        'If the older display-only VirtIO driver is installed, uninstall it first.\r\n'
        'The ARM64X package supports native ARM64 and emulated x64 applications.\r\n'
        'This installer does not change Secure Boot or test-signing settings.\r\n'
        'DirectX 12 is not provided by the iOS DXMT backend.\r\n'
        'Driver source: https://github.com/utmapp/viogpu-wddm (v0.6)\r\n'
    ).encode('ascii')
    image = pycdlib.PyCdlib()
    image.new(interchange_level=3, joliet=3, vol_ident='WINIOS_DIRECTX')
    directories = {PurePosixPath('/'): ''}
    streams = []
    try:
        for path, data in sorted(contents.items(), key=lambda x: str(x[0])):
            parents = list(path.parents)[::-1]
            for parent in parents:
                if parent in directories:
                    continue
                iso_name = directories[parent.parent] + '/D%06d' % len(directories)
                image.add_directory(iso_path=iso_name, joliet_path=str(parent))
                directories[parent] = iso_name
            fp = io.BytesIO(data)
            streams.append(fp)
            alias = directories[path.parent] + '/F%06d.BIN;1' % len(streams)
            image.add_fp(fp, len(data), iso_path=alias, joliet_path=str(path))
        ISO.parent.mkdir(parents=True, exist_ok=True)
        part = ISO.with_suffix('.iso.part')
        image.write(str(part))
        part.replace(ISO)
    finally:
        image.close()
        for stream in streams:
            stream.close()
    tracked.append(ISO)
    write_tools_disk(contents)
    tracked.append(TOOLS_DISK)
    notice = LEGAL / 'Windows-DirectX-NOTICES.txt'
    notice.write_text(
        'WindowsiOS uses the following unmodified iOS runtimes from UTM v5.0.9-2:\n'
        'virglrenderer (MIT), DXMT (LGPL-2.1-or-later, includes LLVM components), libepoxy (MIT), Vulkan Loader (Apache-2.0), ANGLE (BSD-3-Clause).\n'
        'Upstream license texts: UTM-DirectX-Licenses.plist in this directory.\n'
        'DirectX-*-LICENSE.txt contains each graphics component license and its notices.\n'
        'Source and exact dependency revisions: https://github.com/utmapp/UTM/blob/v5.0.9-2/patches/sources\n'
        'https://github.com/utmapp/virglrenderer\nhttps://github.com/utmapp/dxmt\n'
        'https://github.com/utmapp/libepoxy\nhttps://github.com/KhronosGroup/Vulkan-Loader\n'
        'The signed Windows ARM64X guest driver is from https://github.com/utmapp/viogpu-wddm/releases/tag/v0.6\n'
        'No QEMU executable, Apple D3DMetal or proprietary Windows installation image is included.\n', encoding='utf8')
    tracked.append(notice)
    manifest.write_text(json.dumps({'ipa_url': IPA_URL, 'ipa_sha256': IPA_SHA,
        'driver_url': DRIVER_URL, 'driver_sha256': DRIVER_SHA, 'frameworks': FRAMEWORKS,
        'recipe_sha256': recipe_sha, 'probe_sha256': probe_sha,
        'files': {p.relative_to(ROOT).as_posix(): digest(p) for p in sorted(tracked)}}, indent=2), encoding='utf8')
    print('Verified DirectX runtime: ' + str(OUT))
    print('Signed ARM64X driver ISO: ' + str(ISO))
    print('Windows desktop recovery disk: ' + str(TOOLS_DISK))

if __name__ == '__main__':
    main()
