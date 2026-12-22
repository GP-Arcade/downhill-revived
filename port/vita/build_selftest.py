"""Build the Vita's wasm2c self-test VPK (no game code or data).

    python3 port/vita/build_selftest.py [--wabt DIR] [--out DIR]

The synthetic module port/vita/selftest_core_vita.c goes the way the game's core goes on the Vita:
clang to wasm32, WABT's wasm2c to C, port/tools/prepare_wasm2c.py, then VitaSDK's GCC with
port/vita/memory_access.h (the page table) in place of port/host64's, guest_memory_vita.c, the
shared fibers (port/host64/fiber.c) with the ARMv7 switch, and port/vita/selftest_vita.c. The VPK
(title ID DHDT00001) writes ux0:data/downhill/selftest.log and leaves.

Needs: clang with the wasm32 target and wasm-ld, WABT 1.0.42 (wasm2c and its wasm-rt files),
VitaSDK (VITASDK set, its bin on PATH).
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'port/tools'))
from prepare_wasm2c import prepare, MEMCHECK_SKIP_OLD, MEMCHECK_SKIP_NEW  # noqa: E402

VITA = ROOT / 'port/vita'
HOST64 = ROOT / 'port/host64'
# The core's flags on the Vita (build_vita_core.py uses the same list).
VITA_CFLAGS = ['-O2', '-mcpu=cortex-a9', '-mthumb', '-mfpu=neon', '-mfloat-abi=hard',
               '-ffp-contract=off', '-frounding-math', '-fsignaling-nans', '-fno-strict-aliasing', '-fwrapv',
               '-ftrivial-auto-var-init=zero', '-DWASM_RT_STACK_DEPTH_COUNT=1',
               '-DWASM_RT_MAX_CALL_STACK_DEPTH=512', '-DWASM_RT_MEMCHECK_BOUNDS_CHECK=1',
               '-DWASM_RT_SKIP_BOUNDS_CHECKS=1', '-Dsiglongjmp=longjmp', '-DWASM_RT_USE_MMAP=0', '-DHOST64_TWO_PARTS=0']


def run(cmd, cwd):
    print(' '.join(map(str, cmd)), flush=True)
    subprocess.run(list(map(str, cmd)), cwd=cwd, check=True)


def vita_prepare(path):
    """prepare_wasm2c.prepare, and the bounds-check skip in the unit itself (one unit: no -impl.h)."""
    prepare(path)
    text = path.read_text()
    if MEMCHECK_SKIP_OLD in text:
        text = text.replace(MEMCHECK_SKIP_OLD, MEMCHECK_SKIP_NEW)
    path.write_text(text)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--wabt', type=Path, default=Path(os.environ.get('WABT_DIR', '/opt/wabt')))
    p.add_argument('--out', type=Path, default=ROOT / 'build/vita-selftest')
    a = p.parse_args()
    vitasdk = Path(os.environ['VITASDK'])
    out = a.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    run(['clang', '--target=wasm32', '-O2', '-nostdlib', '-ffp-contract=off',
         '-Wl,--no-entry', '-Wl,--initial-memory=%d' % 0x71000000,
         '-Wl,--stack-first', '-Wl,--global-base=1880096768',
         '-Wl,--max-memory=%d' % 0x72000000, '-Wl,--export=__stack_pointer',
         '-Wl,-z,stack-size=1048576', VITA / 'selftest_core_vita.c', '-o', out / 'core.wasm'], out)
    run([a.wabt / 'bin/wasm2c', out / 'core.wasm', '-n', 'core', '-o', out / 'core.c'], out)
    vita_prepare(out / 'core.c')
    rt = a.wabt / 'share/wabt/wasm2c'
    cc = 'arm-vita-eabi-gcc'
    inc = ['-I' + str(VITA), '-I' + str(a.wabt / 'include'), '-I' + str(rt), '-I' + str(HOST64), '-I' + str(out)]
    sources = [out / 'core.c', rt / 'wasm-rt-impl.c', VITA / 'guest_memory_vita.c', HOST64 / 'fiber.c',
               HOST64 / 'fiber_armv7.c', HOST64 / 'fp_mode.c', VITA / 'selftest_vita.c']
    objects = []
    for s in sources:
        obj = out / (s.stem + '.o')
        extra = ['-I' + str(VITA / 'compat')] if s.name == 'wasm-rt-impl.c' else []
        run([cc, *VITA_CFLAGS, '-g', *inc, *extra, '-c', s, '-o', obj], out)
        objects.append(obj)
    elf = out / 'selftest.elf'
    run([cc, '-Wl,-q', *objects, '-o', elf, '-lSceRtc_stub', '-lSceSysmem_stub', '-lSceLibKernel_stub',
         '-lSceKernelThreadMgr_stub', '-lSceIofilemgr_stub', '-lpthread', '-lm'], out)
    run(['vita-elf-create', elf, out / 'selftest.velf'], out)
    run(['vita-make-fself', '-c', out / 'selftest.velf', out / 'eboot.bin'], out)
    run(['vita-mksfoex', '-s', 'TITLE_ID=DHDT00001', '-d', 'ATTRIBUTE2=12', 'Downhill Vita self-test',
         out / 'param.sfo'], out)
    run(['vita-pack-vpk', '-s', out / 'param.sfo', '-b', out / 'eboot.bin', out / 'dhd-selftest.vpk'], out)
    print('built', out / 'dhd-selftest.vpk')


if __name__ == '__main__':
    main()
