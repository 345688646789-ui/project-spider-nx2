"""Cross-compiles the online module (The Hunter's Dream route) into build/online/libbbnet-switch.a.

Usage: python3 -I build-online.py [--only SUBSTRING]

Sources: the module's thd/ backend, its glue (BBNET_THD_ONLY: no shadNet), shadPS4's sceHttp, sceHttp2
and sceSsl2 (the game's own web traffic, sent to The Hunter's Dream), and compat/ (getifaddrs over
nifm, the console's root certificates, timegm, accept4). They are linked into one relocatable object
whose symbols are made local except the module's interface (bbnet_*), so the module's copies of
shadPS4 code never meet the renderer's. The module is GPL-3.0-or-later (thd/ is adapted from bbhost).
"""
from pathlib import Path
import os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

here = Path(__file__).resolve().parent
root = here.parent
third = root/'third_party'
sdk = Path(os.environ['DEVKITPRO'])
m = here/'bbnet20'
rgpu = root/'renderer'
out = root/'build/online'
only = sys.argv[sys.argv.index('--only') + 1] if '--only' in sys.argv else None
bin_ = sdk/'devkitA64/bin'

vendor = m/'vendor/shadps4'
sources = sorted((m/'thd').glob('*.cpp')) + sorted((m/'compat/common').glob('*.cpp')) + [
    m/'bbnet_glue.cpp',
    vendor/'core/libraries/network/http.cpp',
    vendor/'core/libraries/network/http2.cpp',
    vendor/'core/libraries/network/ssl2.cpp',
    here/'compat/bb_ifaddrs.c',
    here/'compat/bb_online_ca.c',
    here/'compat/bb_switch_posix.c',
]

include_dirs = [here/'compat', m/'include', m/'compat', m, vendor,
                rgpu, rgpu/'shim', rgpu/'shadps4', here,
                third/'httplib', third/'nlohmann-json/include',
                sdk/'portlibs/switch/include', sdk/'libounce/include',
                third/'magic_enum/include', third/'fmt/include', third/'vulkan-headers/include',
                rgpu/'compat', third/'miniz']
include_dirs += sorted((third/'boost/libs').glob('*/include'))

flags = ['-mcpu=cortex-a78c+crypto', '-mtp=soft', '-ftls-model=local-exec', '-fPIE',
         '-ffunction-sections', '-fdata-sections', '-O2', '-g', '-DNDEBUG', '-D__SWITCH__',
         '-D__SWITCH2__', '-DBOOST_ASIO_STANDALONE', '-DBBNET_THD_ONLY=1',
         '-DCPPHTTPLIB_MBEDTLS_SUPPORT', '-DCPPHTTPLIB_ZLIB_SUPPORT',
         '-DMINIZ_NO_ZLIB_COMPATIBLE_NAMES', '-DBBNET_PORT_VERSION="switch"',
         '-fvisibility=hidden', '-w', '-MMD', f'-ffile-prefix-map={root}=.']
cxx_flags = ['-std=gnu++23', '-fvisibility-inlines-hidden', '-include', str(rgpu/'shim/bbport_arm64_compat.h'),
             '-include', str(here/'compat/bb_switch_posix.h')]


def build(src):
    rel = src.relative_to(root)
    obj = out/'obj'/rel.with_suffix('.o')
    obj.parent.mkdir(parents=True, exist_ok=True)
    cxx = src.suffix == '.cpp'
    cc = str(bin_/('aarch64-none-elf-' + ('g++' if cxx else 'gcc')))
    extra = cxx_flags if cxx else ['-std=gnu11']
    cmd = [cc, *extra, *flags, *['-I' + str(d) for d in include_dirs], '-c', str(src), '-o', str(obj)]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log = out/'log'/rel.with_suffix('.log')
    log.parent.mkdir(parents=True, exist_ok=True)
    log.write_text(p.stdout)
    errs = [l for l in p.stdout.splitlines() if 'error' in l and ': ' in l]
    return rel, obj, p.returncode, errs[:3]


todo = [s for s in sources if not only or only in str(s)]
with ThreadPoolExecutor(8) as ex:
    results = list(ex.map(build, todo))
failed = [r for r in results if r[2] != 0]
for rel, _, _, errs in failed:
    print('FAILED', rel)
    for e in errs:
        print('   ', e[:300])
print(f'online: {len(results) - len(failed)} compiled, {len(failed)} failed of {len(results)}')
if failed or only:
    sys.exit(1 if failed else 0)

# One relocatable object; everything but the interface (hidden) becomes local.
objs = [str(out/'obj'/s.relative_to(root).with_suffix('.o')) for s in sources]
merged = out/'bbnet-switch.o'
subprocess.run([str(bin_/'aarch64-none-elf-ld'), '-r', '-o', str(merged), *objs], check=True)
# The module's inline functions and template copies come in COMDAT groups, which the NRO's link
# would merge with the renderer's of the same name (a different shadPS4, so a different layout)
# and then find its references pointing into discarded copies. Without the groups they are plain
# sections: the hidden ones stay the module's own, as in a -Bsymbolic shared library; the
# default-visibility ones (the C++ library's) stay weak and merge as usual.
subprocess.run([str(bin_/'aarch64-none-elf-objcopy'), '--localize-hidden', '--remove-section=.group',
                str(merged)], check=True)
lib = out/'libbbnet-switch.a'
lib.unlink(missing_ok=True)
subprocess.run([str(bin_/'aarch64-none-elf-ar'), 'qcs', str(lib), str(merged)], check=True)
print('PASS', lib)
