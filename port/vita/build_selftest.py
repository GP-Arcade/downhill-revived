"""Build the Vita's wasm2c self-test VPK (no game code or data).

    python3 port/vita/build_selftest.py [--wabt DIR] [--out DIR]

The synthetic module port/vita/selftest_core_vita.c goes the way the game's core goes on the Vita:
clang to wasm32, then port/vita/build_vita_core.py (wasm2c, prepare_wasm2c.py, the glue, VitaSDK)
into a core module, core.suprx. The app, port/vita/selftest_vita.c over guest_memory_vita.c, the
shared fibers (port/host64/fiber.c with the ARMv7 switch) and vita_core.c, loads it from its own
folder (the game's app loads the game's core from ux0:data/downhill/ instead). The VPK (title ID
DHDT00001) writes ux0:data/downhill/selftest.log and leaves.

Needs: clang with the wasm32 target and wasm-ld, WABT 1.0.42, VitaSDK (VITASDK set).
"""
import argparse
import os
import shutil
import subprocess
from pathlib import Path

import build_vita_core as core

ROOT = core.ROOT
VITA = core.VITA
HOST64 = ROOT / 'port/host64'


def run(cmd, cwd):
    print(' '.join(map(str, cmd)), flush=True)
    subprocess.run(list(map(str, cmd)), cwd=cwd, check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--wabt', type=Path, default=Path(os.environ.get('WABT_DIR', '/opt/wabt')))
    p.add_argument('--out', type=Path, default=ROOT / 'build/vita-selftest')
    a = p.parse_args()
    out = a.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    run(['clang', '--target=wasm32', '-O2', '-nostdlib', '-ffp-contract=off',
         '-Wl,--no-entry', '-Wl,--initial-memory=%d' % 0x71000000,
         '-Wl,--stack-first', '-Wl,--global-base=1880096768',
         '-Wl,--max-memory=%d' % 0x72000000, '-Wl,--export=__stack_pointer',
         '-Wl,-z,stack-size=1048576', VITA / 'selftest_core_vita.c', '-o', out / 'selftest.wasm'], out)
    run(['python3', VITA / 'build_vita_core.py', out / 'selftest.wasm', '--out', out / 'core', '--wabt', a.wabt,
         '--outputs', '1'], out)
    core.patched_wasm_rt_h(a.wabt, out)   # the app shares the core's plain-global call-depth counter
    cc = 'arm-vita-eabi-gcc'
    flags = [*core.CORE_CFLAGS, '-g', '-include', str(VITA / 'vita_app_core.h'),
             '-DVITA_API_HASH=0x%08xu' % core.api_hash(),
             '-I' + str(out), '-I' + str(VITA), '-I' + str(a.wabt / 'include'), '-I' + str(HOST64)]
    sources = [VITA / 'guest_memory_vita.c', VITA / 'vita_core.c', HOST64 / 'fiber.c', HOST64 / 'fiber_armv7.c',
               HOST64 / 'fp_mode.c', VITA / 'selftest_vita.c']
    objects = []
    for s in sources:
        obj = out / (s.stem + '.o')
        run([cc, *flags, '-c', s, '-o', obj], out)
        objects.append(obj)
    elf = out / 'selftest.elf'
    run([cc, '-Wl,-q', *objects, '-o', elf, '-lSceRtc_stub', '-lSceSysmem_stub', '-lSceLibKernel_stub',
         '-lSceKernelThreadMgr_stub', '-lSceKernelModulemgr_stub', '-lSceIofilemgr_stub', '-lpthread', '-lm'], out)
    run(['vita-elf-create', elf, out / 'selftest.velf'], out)
    run(['vita-make-fself', '-c', out / 'selftest.velf', out / 'eboot.bin'], out)
    run(['vita-mksfoex', '-s', 'TITLE_ID=DHDT00001', '-d', 'ATTRIBUTE2=12', 'Downhill Vita self-test',
         out / 'param.sfo'], out)
    run(['vita-pack-vpk', '-s', out / 'param.sfo', '-b', out / 'eboot.bin',
         '-a', '%s=core.suprx' % (out / 'core/core.suprx'), out / 'dhd-selftest.vpk'], out)
    print('built', out / 'dhd-selftest.vpk')


if __name__ == '__main__':
    main()
