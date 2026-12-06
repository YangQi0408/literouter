#!/usr/bin/env python3
"""Stage relocatable Linux programs and the desktop app's complete runtime closure.

Only copies/mutates newly staged files. Never patches a build or installed binary.
The CLI uses system glibc; the desktop app's launcher selects one matching
private loader/runtime pair and its shared closure. Missing dependencies fail
packaging. The gateway itself lives inside the desktop process, so this closure
is also what the gateway needs when it is started from the GUI.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

from patch_elf_interp import patch_file


def run(*arguments):
    return subprocess.check_output(arguments, text=True, stderr=subprocess.STDOUT)


def closure(binary: Path):
    text = run('ldd', str(binary))
    if 'not found' in text:
        raise RuntimeError('unresolved desktop dependency:\n' + text)
    result = {}
    for line in text.splitlines():
        match = re.match(r'\s*(\S+) => (/\S+) \(', line)
        if match:
            name, source = match.groups()
            if name.startswith('/') and Path(name).name == 'ld-linux-x86-64.so.2':
                name = 'ld-linux-x86-64.so.2'
            result[name] = Path(source).resolve(strict=True)
    # ldd is a system-loader trace, and can report its OWN loader even for a
    # program built against another glibc. The ELF PT_INTERP is authoritative.
    interpreter = Path(run('patchelf', '--print-interpreter', str(binary)).strip()).resolve(strict=True)
    result[interpreter.name] = interpreter
    libc = result.get('libc.so.6')
    if libc is None or not interpreter.is_relative_to(libc.parent.parent):
        raise RuntimeError('desktop loader and libc are not from the same runtime payload')
    # GIO loads its modules with dlopen, so ldd never lists what they need. Those
    # modules (dconf, gvfs) fail to load without libgcc_s, which costs settings
    # persistence and input methods but not the window itself — silent, so it
    # has to be added by hand. It must come from the same payload as libc, or a
    # newer libgcc would need a libc the user's system does not have.
    gcc = gccRuntime(libc)
    if gcc is not None:
        result['libgcc_s.so.1'] = gcc
    return result


def gccRuntime(libc: Path):
    """libgcc_s from the same registry as the staged libc, or nothing.

    It ships in a separate gcc-runtime payload, so it is not found by walking
    the libc directory. Its ABI is stable, and the staged libc is always the
    newer side of the pair, so the newest available payload is the right pick.
    """
    registry = next((parent for parent in libc.parents if parent.name == 'xpkgs'), None)
    if registry is None:
        return None
    found = sorted(registry.glob('xim-x-gcc-runtime/*/lib64/libgcc_s.so.1'))
    return found[-1].resolve(strict=True) if found else None


def relocate(binary: Path, rpath: str):
    if not patch_file(str(binary)):
        raise RuntimeError(f'could not relocate interpreter: {binary}')
    run('patchelf', '--set-rpath', rpath, str(binary))


def reject_private_paths(checked: str, output: Path):
    # A runner's own staging directory is the package under test, not an old
    # registry dependency. Validate resolved paths rather than matching its home.
    for source in re.findall(r'=>\s+(/\S+)', checked):
        path = Path(source).resolve()
        if path.is_relative_to(output.resolve()):
            continue
        if '/.mcpp/' in source or '/home/runner/' in source:
            raise RuntimeError('staged program still reaches build-private paths:\n' + checked)


def stage(cli: Path, desktop: Path, output: Path):
    output.mkdir(parents=True, exist_ok=True)
    if (output / 'literouter').exists() or (output / 'literouter-desktop').exists():
        raise RuntimeError('refusing to replace an already staged program')
    libraries = closure(desktop)
    runtime = output / 'lib/desktop'
    runtime.mkdir(parents=True)
    provenance = []
    # The desktop app's GLib closure can require newer glibc than a user's system.
    # Stage the matching loader/libc pair, not just a loader paired with another
    # libc. The CLI deliberately remains a plain system-glibc executable.
    for name, source in libraries.items():
        if '/' in name:
            raise RuntimeError(f'absolute dependency is not portable: {name}')
        target = runtime / name
        shutil.copy2(source, target)
        provenance.append({'name': name, 'source_name': source.name,
                           'payload': next(('/'.join(source.relative_to(parent).parts[:2])
                                            for parent in source.parents if parent.name == 'xpkgs'),
                                           'workspace-built'),
                           'sha256_before_relocation': hashlib.sha256(source.read_bytes()).hexdigest()})
        if name != 'ld-linux-x86-64.so.2':
            run('patchelf', '--set-rpath', '$ORIGIN', str(target))
        needed = run('patchelf', '--print-needed', str(target)).splitlines()
        for dependency in needed:
            if '/' in dependency:
                raise RuntimeError(f'{name} has an absolute DT_NEEDED: {dependency}')
    for source, name, rpath in [(cli, 'literouter', '$ORIGIN'),
                                (desktop, 'lib/desktop/literouter-desktop.bin', '$ORIGIN')]:
        target = output / name
        shutil.copy2(source, target)
        target.chmod(0o755)
        relocate(target, rpath)
        # Resolve using ONLY the relocatable search paths, not old registry
        # rpaths or LD_LIBRARY_PATH inherited from a developer shell.
        checker = ['ldd', str(target)] if name == 'literouter' else [
            str(runtime / 'ld-linux-x86-64.so.2'), '--library-path', str(runtime), '--list', str(target)]
        checked = subprocess.check_output(checker, text=True,
            env=os.environ | {'LD_LIBRARY_PATH': ''}, stderr=subprocess.STDOUT)
        if 'not found' in checked:
            raise RuntimeError('staged program is missing libraries:\n' + checked)
        reject_private_paths(checked, output)
    launcher = output / 'literouter-desktop'
    launcher.write_text('''#!/bin/sh
set -eu
app_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime="$app_dir/lib/desktop"
# HuxerUI resolves resources next to /proc/self/exe. The real executable here
# is runtime/literouter-desktop.bin, while the staged resource package sits at
# the launcher root; point the framework at it explicitly.
HUXERUI_RESOURCES_DIR="$app_dir/literouter-desktop.resources"
export HUXERUI_RESOURCES_DIR
exec "$runtime/ld-linux-x86-64.so.2" --library-path "$runtime" \\
  --argv0 "$app_dir/literouter-desktop" "$runtime/literouter-desktop.bin" "$@"
''')
    launcher.chmod(0o755)
    # --list alone does not perform every relocation. Execute the actual entry
    # point so mismatched GLIBC_PRIVATE loader symbols cannot pass packaging.
    subprocess.run([str(launcher), '--help'], check=True, timeout=15,
                   env=os.environ | {'LD_LIBRARY_PATH': ''}, capture_output=True)
    # A tarball has no installer, so a freedesktop menu entry has to ship inside
    # it. Paths cannot be baked in: the archive is extracted wherever the user
    # wants it, so this is a template the install script fills from $PREFIX.
    (output / 'literouter.desktop.in').write_text('''[Desktop Entry]
Type=Application
Name=literouter
Comment=Local AI relay gateway
Exec=@EXEC@ --serve
Icon=@ICON@
Terminal=false
Categories=Development;
StartupWMClass=literouter
''')
    root = Path(__file__).resolve().parents[1]
    assets = output / 'assets'
    assets.mkdir(exist_ok=True)
    for name in ['literouter.png', 'literouter.ico']:
        shutil.copy2(root / 'desktop/assets' / name, assets / name)
    # HuxerUI looks up both its index (`huxerui/resources.bin`) and payload
    # files (`huxerui/huxerui/images/*.huxv`, notices, etc.) under
    # `<program>.resources`. Copy the complete resource tree from the build output
    # rather than only `resources.bin`, otherwise widgets like checkboxes fail
    # once opened.
    compiled_resources = desktop.parent / f'{desktop.name}.resources'
    compiled_index = compiled_resources / 'huxerui' / 'resources.bin'
    if not compiled_index.is_file():
        raise RuntimeError(f'HuxerUI built-in resources are missing: {compiled_index}')
    shutil.copytree(compiled_resources, output / f'{desktop.name}.resources', dirs_exist_ok=True)
    (output / 'RUNTIME-LIBRARIES.json').write_text(json.dumps(provenance, indent=2) + '\n')
    print(f'Staged Linux CLI + desktop and {len(libraries)} shared runtime libraries at {output}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', type=Path, required=True)
    parser.add_argument('--desktop', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    stage(args.cli.resolve(), args.desktop.resolve(), args.output.resolve())
