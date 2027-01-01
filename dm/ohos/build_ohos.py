#!/usr/bin/env python3
# HarmonyOS build of the host: the host and graphics sources, the Darwin compatibility layer
# (dm/compat, plain POSIX) and the OHOS front end / graphics backend (dm/ohos/*.c), built with the
# OHOS SDK's clang for aarch64-linux-ohos. The platform-neutral Vulkan replay lives in dm/gfx/vk.
#   build_ohos.py --game <title ID> [--sdk <OHOS SDK dir>] [--out <dir>] [--jobs N] [--exe] [--lib] [--only-compile] [--release]
# Outputs in <out> (default dm/ohos/out/<title ID>): dmhost (an executable for the shell: headless, no window) and libdmhost.so (the HAP's native module).
import argparse, concurrent.futures as cf, hashlib, os, re, shutil, subprocess, sys
from pathlib import Path

DM = Path(__file__).resolve().parent.parent          # dm/
ap = argparse.ArgumentParser()
ap.add_argument('--game', help="a game id bakes that profile's constants in (--profile builtin); without it the library runs every game from the pack's profile.tsv (--profile runtime), which is what the HAP carries")
# P4.1: builtin writes the profile's constants into the binary (Mac/iOS and the OHOS fallback); runtime writes the table the
# host fills from the pack's profile.tsv, so one library runs every game. The two build into separate output folders.
# Without --game only runtime exists: there is no profile to bake in, and the pack's profile.tsv is the only source.
ap.add_argument('--profile', choices=('builtin', 'runtime'))
ap.add_argument('--sdk', default=os.environ.get('OHOS_SDK'))
ap.add_argument('--out')
ap.add_argument('--jobs', type=int, default=os.cpu_count() or 8)
ap.add_argument('--exe', action='store_true'); ap.add_argument('--lib', action='store_true')
ap.add_argument('--only-compile', action='store_true', help='compile every source and report errors, no link')
ap.add_argument('--keep-going', action='store_true')
ap.add_argument('-O', default='2')
ap.add_argument('--gfx', default='vk', choices=('vk', 'null'))
ap.add_argument('--release', action='store_true')
ap.add_argument('--check-patches', action='store_true', help='run test_ohos_patches.py first: fail the build if a shared file no longer reproduces from upstream main + dm/ohos/patches (stale queue or accidental edit)')
ap.add_argument('--upstream-dir', help="an extracted upstream dm/ for --check-patches (default: the nested repo's upstream/main ref)")
a = ap.parse_args()
NAME = a.game or 'runtime'                       # the output folder's name; no game = the one runtime library
a.profile = a.profile or ('builtin' if a.game else 'runtime')
if a.profile == 'builtin' and not a.game:
    sys.exit('build_ohos.py: --profile builtin needs --game (there is no profile to bake in); leave both out for the runtime library')
if a.check_patches:
    subprocess.run([sys.executable, str(DM / 'tools/test_ohos_patches.py')] + (['--upstream-dir', a.upstream_dir] if a.upstream_dir else []), check=True)
if not (a.exe or a.lib): a.exe = a.lib = True

# ---- toolchain -----------------------------------------------------------------------------------------------------------------------------
def has_clang(d):
    return (d / 'native/llvm/bin/clang.exe').exists() or (d / 'native/llvm/bin/clang').exists()
def find_sdk():
    # DevEco Studio's own SDK (sdk/default/openharmony): the layout mkhap.py and platform_ohos.py find hdc in, so a stock install needs no variable
    deveco = [Path(h) / 'sdk/default/openharmony' for h in (os.environ.get('DEVECO_HOME'), r'E:\Program Files\Huawei\DevEco Studio',
                                                           r'D:\dev-echo\DevEco Studio', r'C:\Program Files\Huawei\DevEco Studio') if h]
    cands = ([Path(a.sdk)] if a.sdk else []) + [Path(os.environ[e]) for e in ('OHOS_SDK', 'DEVECO_SDK_HOME', 'HOS_SDK_HOME') if os.environ.get(e)]
    cands += [Path('D:/dev-echo/open-sdk'), Path.home() / 'AppData/Local/OpenHarmony/Sdk'] + deveco
    for base in cands:
        if has_clang(base): return base
        if base.is_dir():   # one level down: open-sdk/<version>, Huawei/Sdk/<api>
            for sub in sorted([p for p in base.iterdir() if p.is_dir()], reverse=True):
                if has_clang(sub): return sub
    return None
sdk = find_sdk()
if not sdk:
    sys.exit('build_ohos.py: no OHOS SDK found (pass --sdk <dir> or set OHOS_SDK; the dir holds native/llvm/bin/clang)')
sdk = sdk.resolve(); bin_ = sdk / 'native/llvm/bin'
CC = str(bin_ / ('clang.exe' if os.name == 'nt' else 'clang')); SYSROOT = str(sdk / 'native/sysroot')
TARGET = '--target=aarch64-linux-ohos'
out = Path(a.out) if a.out else DM / 'ohos/out' / (NAME + ('-release' if a.release else '') + ('-rt' if a.profile == 'runtime' and a.game else ''))
DBG = [] if a.release else ['-g']
obj = out / 'obj'; gen = out / 'gen'; obj.mkdir(parents=True, exist_ok=True); (gen / NAME).mkdir(parents=True, exist_ok=True)

# ---- generated headers ---------------------------------------------------------------------------------------------------------------------
stale_gp = gen / NAME / 'game_profile.h'
if stale_gp.exists(): stale_gp.unlink()
subprocess.run([sys.executable, str(DM / 'tools/gen_arm32_bridges.py'), str(gen / NAME / 'arm32_bridges_gen.h')], check=True)
if a.profile == 'runtime' and a.game:   # the rows a pack carries; kept beside the library so a device test can push it
    subprocess.run([sys.executable, str(DM / 'games/game.py'), 'profile', a.game, str(out / 'profile.tsv')], check=True)

# the backend's own small shaders (dm/gfx/vk/shaders): glslc (a Vulkan SDK's, or $GLSLC) → gen/<game>/<name>_<stage>.spv.h
def find_glslc():
    cands = [os.environ.get('GLSLC')]
    for base in (Path('E:/build-tool/VulkanSDK'), Path('C:/VulkanSDK'), Path(os.environ.get('ANDROID_NDK_HOME') or '/nonexistent')):
        if base and Path(base).is_dir():
            for p in sorted([Path(base)] + [d for d in Path(base).iterdir() if d.is_dir()], reverse=True):
                cands += [str(p / 'Bin/glslc.exe'), str(p / 'shader-tools/windows-x86_64/glslc.exe'), str(p / 'shader-tools/linux-x86_64/glslc')]
    return next((Path(c) for c in cands if c and Path(c).exists()), None)
GLSLC = find_glslc()
for sh in sorted((DM / 'gfx/vk/shaders').glob('*.*')):
    hdr = gen / NAME / f'{sh.stem}_{sh.suffix[1:]}.spv.h'
    if hdr.exists() and hdr.stat().st_mtime > sh.stat().st_mtime: continue
    if not GLSLC: sys.exit(f'build_ohos.py: {sh.name} needs glslc (set GLSLC to a glslc binary)')
    spv = gen / f'{sh.name}.spv'
    subprocess.run([str(GLSLC), '--target-env=vulkan1.1', '-O', str(sh), '-o', str(spv)], check=True)
    data = spv.read_bytes(); n = len(data) // 4
    words = ', '.join(str(int.from_bytes(data[i * 4:i * 4 + 4], 'little')) for i in range(n))
    hdr.write_text(f'// generated from dm/gfx/vk/shaders/{sh.name} by build_ohos.py (glslc)\nstatic const uint32_t {sh.stem}_{sh.suffix[1:]}_spv[] = {{{words}}};\n')

def srcs(*globs): return [p for g in globs for p in sorted(DM.glob(g))]
HOST = [p for p in srcs('host/*.c') if p.name not in ('hle_movie_avc.c', 'hle_movie_av1.c', 'game_profile_rt.c')]   # OHOS stubs in dm/ohos: movie_avc_ohos.c, movie_av1_stub_ohos.c; game_profile.c is upstream's runtime profile loader
GFX = [p for p in srcs('gfx/*.c', 'gfx/nvn/*.c', 'gfx/tex/*.c') if p.name not in ('nvn_arch_trim.c',)]   # Mac Metal-only PSO archive trimmer (called by nvn_mtl.m)
# the platform-neutral Vulkan replay backend (dm/gfx/vk); only its present/window file is OHOS-specific (dm/ohos/gfx_vk_present_ohos.c)
VKB = srcs('gfx/vk/gfx_common.c', 'gfx/vk/gfx_vk_core.c', 'gfx/vk/gfx_vk_exec.c', 'gfx/vk/gfx_vk_shader.c', 'gfx/vk/gfx_vk_tex.c')
if a.gfx == 'null': VKB = srcs('gfx/vk/gfx_common.c', 'gfx/vk/gfx_null.c')
COMPAT = srcs('compat/*.c')
PORT = [p for p in srcs('ohos/*.c') if p.name != 'cheats_stub_ohos.c']
if a.gfx != 'vk': PORT = [p for p in PORT if p.name != 'gfx_vk_present_ohos.c']
ASM = srcs('host/entry.S', 'host/arm32_entry.S', 'gfx/nvn/nvn_entry.S', 'gfx/nvn/nvn_thunks.S')
VPX = srcs('third_party/libvpx/**/*.c')   # VP9, for the movie decoder (hle_movie.c); its own config headers, warnings off
# libopus: the single-stream and multi-stream Opus decoders the hwopus service hands to hle_codec.c. Upstream
# builds it the same way (Makefile: OPUS_SRC = find third_party/opus -name '*.c'). Its headers come from
# third_party/opus/include, which the compiler line adds below.
# The arm/*_neon_intr.c files are left out: they are the run-time-dispatch NEON kernels, selected by a build that
# defines OPUS_HAVE_RTCD and has the intrinsics Opus' own configure tests for. The generic C paths in the same
# files decode the same streams, which is what this port needs.
OPUS = [p for p in srcs('third_party/opus/**/*.c') if '_neon_intr' not in p.name]
DAV1D_CORE = [p for p in srcs('third_party/dav1d/src/*.c') if not p.name.endswith('_tmpl.c')]
DAV1D_TMPLS = srcs('third_party/dav1d/src/*_tmpl.c')
PORT_SKIP = {'build_ohos.py'}

INC = (['-include', str(DM / 'compat/include/darwin_compat.h')]
       + ['-I' + str(p) for p in (
           DM / 'compat/include', DM / 'ohos/include', DM / 'ohos', DM / 'gfx/vk', DM / 'host',
           DM / 'gfx/nvn', DM / 'gfx/tex', DM / 'gfx/nvn/include', gen / NAME,
           DM / 'third_party/libvpx', DM / 'third_party/stb_vorbis', DM / 'third_party/opus/include',
           DM / 'third_party/dav1d/include', DM / 'third_party/dav1d/config')])
def _read_git_sha():
    try:
        git_dir = DM.parent / '.git'
        if git_dir.is_file():
            txt = git_dir.read_text(encoding='utf-8', errors='replace').strip()
            if txt.startswith('gitdir:'):
                git_dir = (git_dir.parent / txt.split(':', 1)[1].strip()).resolve()
        head = (git_dir / 'HEAD').read_text(encoding='utf-8', errors='replace').strip()
        if head.startswith('ref:'):
            ref = git_dir / head.split(':', 1)[1].strip()
            if ref.is_file():
                head = ref.read_text(encoding='utf-8', errors='replace').strip()
        return head[:12] if head and all(c in '0123456789abcdefABCDEF' for c in head[:7]) else 'dev'
    except OSError:
        return 'dev'

GIT_SHA = _read_git_sha()

CFLAGS = [TARGET, f'--sysroot={SYSROOT}', f'-O{a.O}'] + DBG + ['-fPIC', '-fno-omit-frame-pointer', '-ffixed-x18', '-Wall', '-Wno-unused-function', '-Wno-unused-variable',
          '-Wno-unused-but-set-variable', '-Wno-format', '-Wno-deprecated-declarations', '-Wno-gnu-folding-constant', '-Werror=implicit-function-declaration',
          '-Werror=return-type', '-Werror=incompatible-pointer-types', '-Werror=int-conversion', '-Werror=unsequenced', '-D_GNU_SOURCE', '-DDM_OHOS=1', f'-DDM_GIT_SHA="{GIT_SHA}"', '-fno-strict-aliasing',
          '-fvisibility=hidden'] + (['-DDM_RELEASE=1'] if a.release else [])
VPX_FLAGS = [TARGET, f'--sysroot={SYSROOT}', '-O2'] + DBG + ['-fPIC', '-ffixed-x18', f'-I{DM / "third_party/libvpx"}', f'-I{DM / "third_party/libvpx/config"}', '-w']
# libopus is configured by its own build system upstream; this is the equivalent of what its configure produces on
# a Linux/ARM64 target, which is what the decoder needs and nothing more:
#   VAR_ARRAYS      temporary allocation from the stack, the mode its configure picks when the compiler has VLAs
#   OPUS_HAVE_RTCD  the run-time CPU dispatch table (celt's *_intr.c files), off here: the NEON paths need the
#                   ARM intrinsics Opus' own build selects, and the generic C paths decode the same streams
#   -I celt -I silk -I include   its headers include each other by bare name
OPUS_FLAGS = [TARGET, f'--sysroot={SYSROOT}', '-O2'] + DBG + [
    '-fPIC', '-ffixed-x18', '-w', '-DVAR_ARRAYS', '-DOPUS_BUILD',
    f'-I{DM / "third_party/opus/include"}', f'-I{DM / "third_party/opus/celt"}',
    f'-I{DM / "third_party/opus/silk"}', f'-I{DM / "third_party/opus"}']
DAV1D_FLAGS = [TARGET, f'--sysroot={SYSROOT}', '-O2'] + DBG + [
    '-fPIC', '-ffixed-x18', '-w', '-D_GNU_SOURCE',
    f'-I{DM / "ohos/dav1d_config"}',
    f'-I{DM / "third_party/dav1d/include"}', f'-I{DM / "third_party/dav1d/config"}',
    f'-I{DM / "third_party/dav1d/src"}', f'-I{DM / "third_party/dav1d"}']

stamp = obj / 'flags.stamp'; flags = hashlib.sha256(repr((CFLAGS, INC, DAV1D_FLAGS, VPX_FLAGS, OPUS_FLAGS, CC)).encode()).hexdigest()
if not stamp.exists() or stamp.read_text() != flags:   # compiler flags changed: every object is rebuilt
    shutil.rmtree(obj, ignore_errors=True); obj.mkdir(parents=True, exist_ok=True); stamp.write_text(flags)

def dep_stale(o, d, s):
    if not o.exists() or o.stat().st_mtime < s.stat().st_mtime: return True
    if not d.exists(): return True
    t = o.stat().st_mtime
    txt = d.read_text(errors='replace').replace('\\\n', ' ')
    for f in re.split(r'(?<!\\)\s+', txt.split(':', 1)[1] if ':' in txt else ''):
        f = f.replace('\\ ', ' ').strip()
        if f and Path(f).exists() and Path(f).stat().st_mtime > t: return True
    return False

def compile_one(item):
    s, bd = item if isinstance(item, tuple) else (item, None)
    rel = s.relative_to(DM); tag = f'_b{bd}' if bd else ''
    o = obj / (str(rel).replace(os.sep, '_').replace('/', '_') + tag + '.o'); d = o.with_suffix('.d')
    src = s
    if s.suffix == '.S':   # Mach-O assembly → ELF
        src = gen / (s.stem + '.elf.S')
        if not src.exists() or src.stat().st_mtime < s.stat().st_mtime:
            subprocess.run([sys.executable, str(DM / 'tools/darwin2elf.py'), str(s), str(src)], check=True)
    if not dep_stale(o, d, src): return s, o, 0, ''
    if s.suffix == '.S': fl = [TARGET, f'--sysroot={SYSROOT}', f'-I{DM / "host"}'] + DBG
    elif 'third_party/libvpx' in str(s).replace(os.sep, '/'): fl = VPX_FLAGS
    elif 'third_party/opus' in str(s).replace(os.sep, '/'): fl = OPUS_FLAGS
    elif 'third_party/dav1d' in str(s).replace(os.sep, '/'): fl = DAV1D_FLAGS + ([f'-DBITDEPTH={bd}'] if bd else [])
    else: fl = CFLAGS + INC
    r = subprocess.run([CC] + fl + ['-MMD', '-MF', str(d), '-c', str(src), '-o', str(o)], capture_output=True, text=True, errors='replace')
    return s, o, r.returncode, r.stderr

def build(files):
    objs, failed = [], []
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        for s, o, rc, err in ex.map(compile_one, files):
            objs.append(o)
            if rc: failed.append(s); print(f'--- {s.relative_to(DM)}\n{err.strip()}\n', file=sys.stderr)
            elif err.strip() and '--verbose' in sys.argv: print(err, file=sys.stderr)
    return objs, failed

all_files = HOST + GFX + VKB + COMPAT + PORT + ASM + VPX + OPUS + DAV1D_CORE + [(p, 8) for p in DAV1D_TMPLS] + [(p, 16) for p in DAV1D_TMPLS]
objs, failed = build(all_files)
print(f'compiled {len(all_files)} sources, {len(failed)} failed' + (': ' + ', '.join(str(f.relative_to(DM)) for f in failed) if failed else ''))
if failed and not a.keep_going: sys.exit(1)
if a.only_compile: sys.exit(1 if failed else 0)

LIBS = ['-lvulkan', '-lEGL', '-lGLESv3', '-lhilog_ndk.z', '-lohaudio', '-lnative_window', '-lnative_buffer', '-lnative_vsync', '-lace_napi.z', '-lace_ndk.z',
        '-lnative_media_vdec', '-lnative_media_codecbase', '-lnative_media_core',
        # qos: OH_QoS_SetThreadQoS, the platform's thread scheduling class (compat/darwin_compat.c maps Mach's
        # time-constraint policy onto it; without it every frame thread ran at the default priority)
        '-lqos',
        # NOT -lchild_process. Linking it left OH_Ability_StartNativeChildProcess as an UNDEFINED dynamic symbol in
        # libdmhost.so (measured on the packed HAP: `U OH_Ability_StartNativeChildProcess`), and the device's loader
        # does not resolve that for this app — dlopen("libdmhost.so") then failed outright, so the whole native layer
        # went silent: no dmhost log at all and NAPI never registered. Anything that needs those entry points must
        # resolve them with dlopen/dlsym at call time, the way demo_ohos.c gets libvulkan.
        '-lz', '-lm', '-ldl']
LDFLAGS = [TARGET, f'--sysroot={SYSROOT}', '-fuse-ld=lld', '-Wl,--error-limit=0', '-Wl,-z,max-page-size=16384', '-Wl,--build-id', '-Wl,-z,nostart-stop-gc',
           '-Wl,--no-undefined']   # the loader on the device has no weak fallback: every symbol must resolve at link time
if a.exe:
    r = subprocess.run([CC] + LDFLAGS + ['-pie', '-o', str(out / 'dmhost')] + [o.name for o in objs] + LIBS,
                       cwd=str(obj), capture_output=True, text=True, errors='replace')
    if r.returncode: print(r.stderr.strip(), file=sys.stderr); sys.exit(1)
    print(f'linked {out / "dmhost"}')
if a.lib:
    r = subprocess.run([CC] + LDFLAGS + ['-shared', '-Wl,-soname,libdmhost.so', '-o', str(out / 'libdmhost.so')] + [o.name for o in objs] + LIBS,
                       cwd=str(obj), capture_output=True, text=True, errors='replace')
    if r.returncode: print(r.stderr.strip(), file=sys.stderr); sys.exit(1)
    print(f'linked {out / "libdmhost.so"}')
    shutil.copy2(out / 'libdmhost.so', out / 'libdmhost.unstripped.so')   # symbol table kept for DM_VK_PROF offsets
    if a.release:
        subprocess.run([str(bin_ / ('llvm-strip.exe' if os.name == 'nt' else 'llvm-strip')), '--strip-unneeded', str(out / 'libdmhost.so')], check=True)
        print(f'stripped {out / "libdmhost.so"}: {(out / "libdmhost.so").stat().st_size // 1024} KB')
