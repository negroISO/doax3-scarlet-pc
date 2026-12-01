#!/usr/bin/env python3
"""Package a prebuilt Windows x64 host with this repository for a GitHub release.

The archive holds the tracked repository files at HEAD, the built host from
source/out/gpu and the MSYS2 CLANG64 runtime DLLs it imports (transitively). It
never includes game data: the tree comes from Git and the only binaries added
are the host, the optional DLSS/NR adapters built from this source, and the
dependency DLLs; a forbidden-path scan fails the run otherwise. SOURCES.txt
records the dependency packages, versions and licenses from pacman.

    python tools/Package-Windows.py --msys2-root C:\\msys64 --out dist

Writes <dist>/DOAX3-<Name>-Windows-native-x86_64-candidate.zip and
<dist>/DOAX3-<Name>-SHA256SUMS.txt. Requires a current build (Build.cmd).
"""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
SYSTEM_DLLS = {
    'kernel32.dll', 'user32.dll', 'advapi32.dll', 'shell32.dll', 'ws2_32.dll', 'winmm.dll', 'bcrypt.dll',
    'ntdll.dll', 'pdh.dll', 'ole32.dll', 'oleaut32.dll', 'gdi32.dll', 'comdlg32.dll', 'setupapi.dll',
    'imm32.dll', 'version.dll', 'dbghelp.dll', 'crypt32.dll', 'wintrust.dll', 'shlwapi.dll', 'mpr.dll',
    'dwmapi.dll', 'uxtheme.dll', 'comctl32.dll', 'msvcrt.dll', 'vulkan-1.dll', 'iphlpapi.dll', 'wsock32.dll',
    'ncrypt.dll', 'usp10.dll', 'rpcrt4.dll', 'dwrite.dll', 'msimg32.dll', 'bcryptprimitives.dll',
    'gdiplus.dll', 'dnsapi.dll', 'secur32.dll', 'sspicli.dll', 'powrprof.dll', 'propsys.dll', 'd3d12.dll',
}
FORBIDDEN_FILES = ('eboot.bin', 'param.sfo', 'boot-linked.bin', 'boot.bin', 'content.bin', 'patches.bin',
                   'nvngx', '.prx', '.self', '.sav')
FORBIDDEN_DIRS = ('savedata/', 'user/', 'runtime/')   # path segments; source files named after them are fine
ADAPTERS = ('port_dlss.dll', 'port_nr.dll')


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def imports(objdump, path):
    text = subprocess.run([str(objdump), '-p', str(path)], capture_output=True, text=True).stdout
    return [m.group(1).lower() for m in re.finditer(r'DLL Name:\s*(\S+)', text)]


def dll_closure(objdump, bindir, roots):
    """Every non-system DLL the roots import, directly or through each other, found in bindir."""
    needed, queue, seen = {}, list(roots), set()
    while queue:
        path = queue.pop()
        if not path.is_file() or path.name.lower() in seen:
            continue
        seen.add(path.name.lower())
        for name in imports(objdump, path):
            if name in SYSTEM_DLLS or name.startswith(('api-ms-win-', 'ext-ms-')) or name in needed:
                continue
            source = bindir / name
            if not source.is_file():
                raise SystemExit(f'{path.name} imports {name}, which is not in {bindir} or the Windows system set')
            needed[name] = source
            queue.append(source)
    return needed


def package_info(bash, dlls):
    """{dll: (package, version, license, url)} from pacman; entries pacman cannot answer stay unknown."""
    info = {}
    try:
        env = dict(os.environ, MSYSTEM='CLANG64')
        owners = subprocess.run([str(bash), '-lc', 'pacman -Qo ' + ' '.join(f'/clang64/bin/{n}' for n in sorted(dlls))],
                                capture_output=True, text=True, env=env).stdout
        packages = {}
        for name, package in re.findall(r'/clang64/bin/(\S+) is owned by (\S+)', owners):
            packages.setdefault(package, []).append(name.lower())
        if packages:
            details = subprocess.run([str(bash), '-lc', 'pacman -Qi ' + ' '.join(packages)],
                                     capture_output=True, text=True, env=env).stdout
            fields = {}
            for block in details.split('\n\n'):
                for line in block.splitlines():
                    if ':' in line:
                        key, value = line.split(':', 1)
                        fields[key.strip()] = value.strip()
                if fields.get('Name') in packages:
                    for name in packages[fields['Name']]:
                        info[name] = (fields['Name'], fields.get('Version', '?'), fields.get('Licenses', '?'), fields.get('URL', '?'))
                fields = {}
    except (OSError, subprocess.SubprocessError):
        pass
    for name in dlls:
        info.setdefault(name, ('unknown', '?', '?', 'https://packages.msys2.org/'))
    return info


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    local = ROOT / 'local.json'
    default_msys = json.loads(local.read_text()).get('msys2_root') if local.is_file() else None
    parser.add_argument('--msys2-root', type=Path, default=Path(default_msys or os.environ.get('MSYS2_ROOT', r'C:\msys64')))
    parser.add_argument('--exe', type=Path, help='override source/out/gpu/<target>.exe')
    parser.add_argument('--out', type=Path, default=ROOT / 'dist')
    args = parser.parse_args()
    profile = json.loads((ROOT / 'project.json').read_text())
    msys = args.msys2_root.resolve()
    bindir, bash, objdump = msys / 'clang64/bin', msys / 'usr/bin/bash.exe', msys / 'clang64/bin/llvm-objdump.exe'
    exe = (args.exe or ROOT / 'source/out/gpu' / (profile['target'] + '.exe')).resolve()
    for path in (exe, bash, objdump):
        if not path.is_file():
            parser.error(f'missing {path}; build the host (Build.cmd) and point --msys2-root at an MSYS2 CLANG64 install')
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    short = profile['name'].replace(' ', '-')   # "DOAX3 Fortune" -> DOAX3-Fortune, the release asset prefix
    name = f'{short}-Windows-native-x86_64-candidate'
    app = out / name
    if app.exists():
        shutil.rmtree(app)
    app.mkdir()
    # Tracked files at HEAD: nothing untracked (game data, saves, caches, linked images) can enter.
    archive = subprocess.run(['git', '-C', str(ROOT), 'archive', '--format=tar', 'HEAD'], capture_output=True, check=True).stdout
    with tarfile.open(fileobj=io.BytesIO(archive)) as tree:
        tree.extractall(app, filter='data')
    commit = subprocess.run(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'], capture_output=True, text=True, check=True).stdout.strip()
    gpu = app / 'source/out/gpu'
    gpu.mkdir(parents=True)
    shutil.copy2(exe, gpu / exe.name)
    adapters = [exe.parent / a for a in ADAPTERS if (exe.parent / a).is_file()]
    for adapter in adapters:
        shutil.copy2(adapter, gpu / adapter.name)
    dlls = dll_closure(objdump, bindir, [gpu / exe.name] + adapters)
    for source in dlls.values():
        shutil.copy2(source, gpu / source.name)
    for path in app.rglob('*'):
        rel = path.relative_to(app).as_posix().lower()
        if any(token in rel for token in FORBIDDEN_FILES) or any(rel == d or rel.startswith(d) or f'/{d}' in rel for d in FORBIDDEN_DIRS):
            raise SystemExit(f'forbidden payload in package: {rel}')
    info = package_info(bash, dlls)
    lines = [f'{profile["name"]} native Windows x64 candidate, built from this repository at {commit}.',
             'Source: this archive (GPL-2.0; see LICENSE and docs/provenance.md for lineage and credits).',
             f'Host: {exe.name} sha256 {digest(gpu / exe.name)}.', '',
             'Not included: game executable/data, DLC, firmware, saves, linked images, shader caches,',
             'proprietary NVIDIA DLSS/NR DLLs, graphics drivers. vulkan-1.dll comes with the GPU driver.', '',
             f'Bundled runtime DLLs from MSYS2 CLANG64 ({len(dlls)}), with their packages, versions,',
             'licenses and upstream sources (the same sources build the DLLs; MSYS2 package files and',
             'PKGBUILDs are at https://packages.msys2.org and https://github.com/msys2/MINGW-packages):', '',
             '| DLL | MSYS2 package | Version | License | Upstream |', '|---|---|---|---|---|']
    for dll in sorted(dlls):
        package, version, license_, url = info[dll]
        lines.append(f'| {dll} | {package} | {version} | {license_} | {url} |')
    if adapters:
        lines += ['', 'port_dlss.dll and port_nr.dll are built from the DLSS bridge source in this repository',
                  'and only load with the optional NVIDIA runtime the user supplies (docs/neural-rendering.md).']
    (app / 'SOURCES.txt').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    zipped = out / f'{name}.zip'
    with zipfile.ZipFile(zipped, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as bundle:
        for path in sorted(app.rglob('*')):
            if path.is_file():
                bundle.write(path, path.relative_to(out))
    sums = digest(zipped)
    (out / f'{short}-SHA256SUMS.txt').write_text(f'{sums}  {zipped.name}\n', encoding='utf-8')
    shutil.rmtree(app)
    print(json.dumps({'zip': str(zipped), 'bytes': zipped.stat().st_size, 'sha256': sums, 'commit': commit,
                      'host': exe.name, 'dlls': len(dlls), 'adapters': [a.name for a in adapters]}, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
