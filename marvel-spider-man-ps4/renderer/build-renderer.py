"""Cross-compiles the renderer (shadPS4's video core with this port's changes) into
build/renderer/libbbgpu-switch.a.

Usage: python3 -I build-renderer.py [OUT_DIR] [--only SUBSTRING]
Objects go to OUT_DIR/obj, per-file compiler output to OUT_DIR/log, a summary to OUT_DIR/summary.txt.
"""
from pathlib import Path
import subprocess, sys, os
from concurrent.futures import ThreadPoolExecutor

here = Path(__file__).resolve().parent
root = here.parent
third = root/'third_party'
compat = here/'compat'
sdk = Path(os.environ['DEVKITPRO'])
out = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else root/'build/renderer'
only = sys.argv[sys.argv.index('--only') + 1] if '--only' in sys.argv else None

include_dirs = [compat, here, here/'shim', here/'layer', here/'games', here/'cp',
    here/'shadps4', here/'generated', third/'miniz',
    third/'half/include', third/'sirit/include',
    third/'sirit/src', third/'sirit/externals/SPIRV-Headers/include',
    third/'magic_enum/include', third/'fmt/include', third/'vulkan-headers/include',
    third/'vma/include', third/'robin-map/include', third/'xxhash', third/'SDL3/include',
    sdk/'libounce/include', sdk/'portlibs/switch2/include',
    root/'runner/runtime/src', root/'runner/bbcpu/src', root/'runner/memory',
    third/'zydis/include', third/'zydis/dependencies/zycore/include']
include_dirs += sorted((third/'boost/libs').glob('*/include'))

def sources():
    s = here/'shadps4'
    srcs = [*(s/'video_core').rglob('*.cpp'), *(s/'shader_recompiler').rglob('*.cpp'), *(s/'common').glob('*.cpp'),
            *(s/'core').rglob('*.cpp'), *(here/'shim').rglob('*.cpp'), here/'shim/switch_thread_id.c']
    srcs += [*(here/'layer').glob('*.cpp'), *(here/'games').glob('*.cpp'), *(here/'cp').glob('*.cpp')]
    srcs += [*(third/'sirit/src').rglob('*.cpp'), *(third/'miniz').glob('*.c'), third/'fmt/src/format.cc',
             third/'xxhash/xxhash.c']
    # bb_switch_bbgpu.c and bb_switch_memtrack.c are the app's (runner/bootrun/CMakeLists.txt).
    srcs += [here/'bridge'/n for n in ('bb_switch_desktop_stubs.cpp', 'bb_switch_crash_hooks.cpp',
             'bb_switch_prompts.cpp', 'bb_switch_trophy_popup.cpp', 'bb_switch_shared_font.c',
             'bb_switch_perf_overlay.cpp', 'bb_switch_display_rate.c')]
    return sorted(srcs + [compat/'bbswitch_compat.c'])

flags = ['-mcpu=cortex-a78c+crypto', '-mtp=soft', '-ftls-model=local-exec', '-fPIE', '-ffunction-sections',
         '-fdata-sections', '-O2', '-g', '-DNDEBUG', '-D__SWITCH__', '-D__SWITCH2__', '-DBB_FSR=0',
         '-DBOOST_ASIO_STANDALONE', '-DIMGUI_IMPL_VULKAN_NO_PROTOTYPES', '-DBB_NO_OVERLAY=1',
         '-DVULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL=0', '-w', '-MMD', f'-ffile-prefix-map={root}=.']

def obj_of(src):
    return out/'obj'/src.relative_to(root).with_suffix('.o')

def build(src):
    rel = src.relative_to(root); obj = obj_of(src); obj.parent.mkdir(parents=True, exist_ok=True)
    cxx = src.suffix in ('.cpp', '.cc')
    cc = str(sdk/('devkitA64/bin/aarch64-none-elf-' + ('g++' if cxx else 'gcc')))
    extra = ['-std=gnu++23', '-include', str(here/'shim/bbport_arm64_compat.h')] if cxx else ['-std=gnu11']
    cmd = [cc, *extra, *flags, *['-I' + str(d) for d in include_dirs], '-c', str(src), '-o', str(obj)]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log = out/'log'/rel.with_suffix('.log'); log.parent.mkdir(parents=True, exist_ok=True); log.write_text(p.stdout)
    errs = [l for l in p.stdout.splitlines() if 'error' in l and ': ' in l]
    return rel, p.returncode, errs[:3]

srcs = [s for s in sources() if not only or only in str(s)]
with ThreadPoolExecutor(max_workers=int(os.environ.get('JOBS', '9'))) as ex:
    results = list(ex.map(build, srcs))
bad = sorted(r for r in results if r[1] != 0)
(out/'summary.txt').write_text(f'{len(results) - len(bad)} compiled, {len(bad)} failed of {len(results)}\n' +
    ''.join(f'\n== {rel}\n' + '\n'.join(errs) + '\n' for rel, _, errs in bad))
print(f'renderer: {len(results) - len(bad)} compiled, {len(bad)} failed of {len(results)}')
if bad:
    sys.exit(f'see {out}/summary.txt')
if not only:
    lib = out/'libbbgpu-switch.a'
    lib.unlink(missing_ok=True)
    objs = sorted(str(obj_of(s).relative_to(out)) for s in srcs)
    subprocess.run([str(sdk/'devkitA64/bin/aarch64-none-elf-ar'), 'rcs', str(lib), *objs], cwd=out, check=True)
