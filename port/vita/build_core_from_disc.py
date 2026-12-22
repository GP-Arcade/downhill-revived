"""Build the PS Vita's game core, core.suprx, from your own Downhill Domination disc, in one step.

    python port/vita/build_core_from_disc.py --iso "D:\\PS2\\Downhill Domination (USA).iso" [--copy-to DIR]

(port/vita/BUILD_VITA_CORE.bat runs it and asks for the disc image.)

The Vita app (downhill-vita.vpk) holds no game code. Its game is this core module, built here from
SCUS_971.77 on your USA disc (SCUS-97177), the same way the PC port builds its own:

1. checks that every tool below is installed (and says which are missing, all at once);
2. reads SCUS_971.77 out of the disc image (no 7-Zip needed) into iso/, and checks its SHA-1;
3. tools/split.py: asm/ and assets/ from it (splat);
4. port/tools/build_wasm.py: the game core, build/wasm/dhd_core.wasm;
5. port/vita/build_vita_core.py: wasm2c and VitaSDK, build/vita-core/core.suprx;
6. copies core.suprx to dhd-vita-core/ in the checkout (and to --copy-to if given).

Copy core.suprx and the disc image to ux0:data/downhill/ on the Vita, then start Downhill Domination
Vita. Everything made here is game-derived: keep it to yourself (iso/, asm/, assets/, build/ and
dhd-vita-core/ are for your own use; never share them).

Needs, on Windows (docs/BUILDING.md has the PC port's own steps for the first four):
- Python 3.12+ with the checkout's requirements (python -m pip install -r requirements.txt);
- LLVM for Windows (clang, wasm-ld, llvm-nm, llvm-objcopy, llvm-cxxfilt) on PATH or from scoop;
- wasi-sdk 34, WABT 1.0.42 and SIMDe, where docs/BUILDING.md says (under DHD_DEVCACHES, or
  WASI_SYSROOT, WABT_DIR, SIMDE_DIR);
- VitaSDK (VITASDK set to its folder).
"""
import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHA1 = '4e25a222ad8a475b5d26c2e928e90b5f2b7075eb'
NAME = 'SCUS_971.77'
EXE = '.exe' if os.name == 'nt' else ''
DEVCACHES = Path(os.environ.get('DHD_DEVCACHES') or Path.home() / 'DevCaches')
WASI = Path(os.environ.get('WASI_SYSROOT', str(DEVCACHES / 'wasi-sdk/wasi-sdk-34.0-x86_64-windows/share/wasi-sysroot')))
SIMDE = Path(os.environ.get('SIMDE_DIR', str(DEVCACHES / 'simde-src')))
WABT = Path(os.environ.get('WABT_DIR', str(DEVCACHES / 'wabt/wabt-1.0.42')))
LLVM_TOOLS = ('clang', 'wasm-ld', 'llvm-nm', 'llvm-objcopy', 'llvm-cxxfilt')
VITA_TOOLS = ('arm-vita-eabi-gcc', 'vita-elf-create', 'vita-make-fself')


def say(text):
    print(text, flush=True)


def llvm_tool(name):
    found = shutil.which(name)
    if found:
        return found
    scoop = Path.home() / 'scoop/apps/llvm/current/bin' / (name + EXE)
    return str(scoop) if scoop.exists() else None


def missing_tools():
    """What isn't installed, as lines to show (empty when everything is there)."""
    out = []
    if sys.version_info < (3, 12):
        out.append('Python 3.12 or newer (this is %d.%d)' % sys.version_info[:2])
    try:
        import splat  # noqa: F401
    except ImportError:
        out.append('the checkout\'s Python packages: python -m pip install -r requirements.txt')
    lost = [t for t in LLVM_TOOLS if not llvm_tool(t)]
    if lost:
        out.append('LLVM for Windows on PATH (or scoop install llvm); not found: ' + ', '.join(lost))
    if not (WASI / 'include').is_dir():
        out.append('the wasi-sdk 34 sysroot at %s (or set WASI_SYSROOT)' % WASI)
    if not (SIMDE / 'simde/x86/sse2.h').is_file():
        out.append('the SIMDe source at %s (or set SIMDE_DIR)' % SIMDE)
    if not (WABT / ('bin/wasm2c' + EXE)).is_file() or not (WABT / 'share/wabt/wasm2c/wasm-rt-impl.c').is_file():
        out.append('WABT 1.0.42 at %s (or set WABT_DIR)' % WABT)
    vitasdk = os.environ.get('VITASDK')
    if not vitasdk:
        out.append('VitaSDK, with VITASDK set to its folder')
    else:
        lost = [t for t in VITA_TOOLS if not (Path(vitasdk) / 'bin' / (t + EXE)).is_file()]
        if lost:
            out.append('VitaSDK at %s is missing %s' % (vitasdk, ', '.join(lost)))
    return out


# ---- reading one file out of an ISO 9660 image ----

def iso_file(image, wanted):
    """The bytes of a file in the image's root folder (name without ';1'), or None."""
    with open(image, 'rb') as f:
        f.seek(16 * 2048)
        pvd = f.read(2048)
        if pvd[1:6] != b'CD001':
            raise SystemExit('%s is not a disc image (no ISO 9660 volume in it)' % image)
        root = pvd[156:190]
        extent, size = struct.unpack_from('<I', root, 2)[0], struct.unpack_from('<I', root, 10)[0]
        f.seek(extent * 2048)
        table = f.read(size)
        at = 0
        while at < len(table):
            length = table[at]
            if length == 0:   # records don't cross a sector: go to the next one
                at = (at // 2048 + 1) * 2048
                continue
            record = table[at:at + length]
            name = record[33:33 + record[32]].decode('ascii', 'replace').split(';')[0]
            if name.upper() == wanted.upper():
                start, n = struct.unpack_from('<I', record, 2)[0], struct.unpack_from('<I', record, 10)[0]
                f.seek(start * 2048)
                return f.read(n)
            at += length
    return None


def executable(image):
    target = ROOT / 'iso' / NAME
    if target.exists() and hashlib.sha1(target.read_bytes()).hexdigest() == SHA1:
        say('disc: %s is already in iso/ and checks out' % NAME)
        return
    if not image:
        raise SystemExit('name your disc image: --iso "<path to your .iso>"')
    image = Path(image)
    if not image.is_file():
        raise SystemExit('no file at %s' % image)
    data = iso_file(image, NAME)
    if data is None:
        raise SystemExit('%s has no %s: this tool needs the USA disc (SCUS-97177)' % (image.name, NAME))
    digest = hashlib.sha1(data).hexdigest()
    if digest != SHA1:
        raise SystemExit('%s in %s has SHA-1 %s, not %s: this needs the USA release (SCUS-97177)'
                         % (NAME, image.name, digest, SHA1))
    target.parent.mkdir(exist_ok=True)
    target.write_bytes(data)
    say('disc: %s read from %s, SHA-1 checks out' % (NAME, image.name))


def step(title, cmd):
    say('\n== %s ==' % title)
    say(' '.join(map(str, cmd)))
    r = subprocess.run(list(map(str, cmd)), cwd=ROOT)
    if r.returncode:
        raise SystemExit('%s failed (exit %d): the lines above say why' % (title, r.returncode))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--iso', help='your Downhill Domination (USA) disc image')
    p.add_argument('--copy-to', type=Path, help='also copy core.suprx here (for example the Vita\'s '
                   'ux0:data/downhill folder opened over USB in VitaShell)')
    p.add_argument('--resplit', action='store_true', help='run tools/split.py again even if asm/ exists')
    p.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 2), help='compilers at once')
    a = p.parse_args()

    lost = missing_tools()
    if lost:
        say('Some tools aren\'t installed yet. Each one\'s own instructions (links in docs/BUILDING.md) say how:')
        for line in lost:
            say('  - ' + line)
        raise SystemExit(1)
    say('tools: all found')

    executable(a.iso)
    if a.resplit or not (ROOT / 'asm').is_dir() or not (ROOT / 'assets/vutext.bin').is_file():
        step('split the executable (splat)', [sys.executable, 'tools/split.py'])
    step('build the game core (build_wasm.py)', [sys.executable, 'port/tools/build_wasm.py'])
    wasm = ROOT / 'build/wasm/dhd_core.wasm'
    if not wasm.is_file():
        raise SystemExit('build_wasm.py made no %s' % wasm)
    step('build the Vita core module (build_vita_core.py)',
         [sys.executable, 'port/vita/build_vita_core.py', wasm, '--out', ROOT / 'build/vita-core',
          '--jobs', a.jobs, '--wabt', WABT])
    built = ROOT / 'build/vita-core/core.suprx'
    out = ROOT / 'dhd-vita-core'
    out.mkdir(exist_ok=True)
    shutil.copy2(built, out / 'core.suprx')
    where = [out / 'core.suprx']
    if a.copy_to:
        a.copy_to.mkdir(parents=True, exist_ok=True)
        shutil.copy2(built, a.copy_to / 'core.suprx')
        where.append(a.copy_to / 'core.suprx')
    say('\nDone: ' + ' and '.join(map(str, where)))
    say('On the Vita: put core.suprx and your disc image (.iso) in ux0:data/downhill/, then start '
        'Downhill Domination Vita. Keep core.suprx to yourself: it is built from the game.')


if __name__ == '__main__':
    main()
