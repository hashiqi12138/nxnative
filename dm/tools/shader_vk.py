#!/usr/bin/env python3
# Android shader build: a game's Switch shaders (the package directory shader_split.py writes) → Vulkan SPIR-V + replay reflection, packed into one bundle.
# The same translator as the Apple chain (dm/gfx/tools/dmsh_xlate_bin, Ryujinx's translator with TargetApi.Vulkan) and the same jobs as dmsh_build.py
# (control section / code area / c1 split, the VertexA + VertexB merge, the profile's answer table), but no MSL: Vulkan takes the SPIR-V as it is.
# Geometry shaders are translated as Vulkan geometry shaders (the Apple chain emulates them in compute kernels).
#   DM_GAME=<id> shader_vk.py <package dir> <out bundle> [--jobs N] [--keys k1,k2] [--xlate <dmsh_xlate.dll>] [--capture <dir>]
# --capture: shaders whose code no game file holds, saved on the device by the Vulkan backend (gfx_vk_shader.c vk_shader_missing: <key>.bin = "DMSC", u32 control length, u32 code length,
#   control section, code area), translated beside the package's; a file whose content does not hash to its name, or whose key the package has, is left out
# Bundle (read by the Vulkan backend, dm/android/gfx_vk_shader.c): "DMSV" u32 version, u32 count, then count entries {u64 key, u32 stage, u32 spv_off, u32 spv_len,
#   u32 refl_off, u32 refl_len, u32 pad} sorted by key, then the blobs. refl is compact JSON: bindings, c1, local size, notes.
import argparse, collections, concurrent.futures as cf, hashlib, json, os, re, struct, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent / 'gfx/tools'
sys.path.insert(0, str(TOOLS))
import dmsh_ampere, dmsh_facts, dmsh_chain, spv_single_lane as sg   # noqa: E402  (DM_GAME picks the profile; dmsh_ampere reads an NVN2 control section; sg rewrites subgroup operations)

ap = argparse.ArgumentParser()
ap.add_argument('pkg'); ap.add_argument('out')
ap.add_argument('--jobs', type=int, default=os.cpu_count() or 8)
ap.add_argument('--keys', default='')
ap.add_argument('--dotnet', default=os.environ.get('DOTNET', 'dotnet'))
ap.add_argument('--capture', help='a folder of shaders captured at run time on the device (<key>.bin)')
ap.add_argument('--xlate', help="the translator (dmsh_xlate.dll) to run (default: the iOS chain's dm/gfx/tools/dmsh_xlate_bin; the porter builds one from the in-repo source)")
a = ap.parse_args()

GAME = dmsh_chain.load_game()
FACTS = dmsh_facts.load()
MAP = str(GAME.table('shader_map.tsv'))
XLATE_DLL = a.xlate or str(TOOLS / 'dmsh_xlate_bin/dmsh_xlate.dll')
STAGES = {'vs': 0, 'ps': 1, 'gs': 2, 'hs': 3, 'ds': 4, 'cs': 5}   # NVN stage numbers
# Storage buffers are bound from a 256-byte boundary below their address (gfx_vk_exec.c SB_ALIGN, the same number): Vulkan's largest minStorageBufferOffsetAlignment, so a multiple of
# every device's; the translator offsets every storage access by the address's distance from that boundary (Program.cs QueryHostStorageBufferOffsetAlignment)
SB_ALIGN = 256
# The subgroup operations the Maleoon driver cannot compile, rewritten as a one-lane subgroup (dmsh_build.spv_single_lane).
# On by default for this port: the device this backend targets is a Maleoon 910, and the alternative is a driver crash, not
# a wrong picture. DM_VK_SINGLE_LANE=0 keeps the shaders as the translator made them (a GPU whose driver does support
# subgroup operations runs them exactly then).
SINGLE_LANE = os.environ.get('DM_VK_SINGLE_LANE', '1') != '0'
spv_single_lane = sg.spv_single_lane

def records(d):
    r = [m.start() for m in re.finditer(b'BTCDBTCD', d)]
    return [d[x:(r[k + 1] if k + 1 < len(r) else len(d))] for k, x in enumerate(r)]

SPH_STAGE = {1: 'vs', 2: 'hs', 3: 'ds', 4: 'gs', 5: 'ps'}   # SPH word 0 bits 10..13 (shader_split.py sph_stage)
def captured(d):
    """The run-time captures in folder d (--capture): {key: (stage, record in the package's form)}"""
    out = {}
    for nm in sorted(os.listdir(d)) if d and os.path.isdir(d) else []:
        if not re.fullmatch(r'[0-9a-f]{16}\.bin', nm): continue
        b = open(os.path.join(d, nm), 'rb').read()
        if len(b) < 12 or b[:4] != b'DMSC': print(f'[RED] capture {nm}: not a captured shader', flush=True); continue
        nctl, ncode = struct.unpack_from('<2I', b, 4); ctl, code = b[12:12 + nctl], b[12 + nctl:12 + nctl + ncode]
        if len(code) != ncode or len(ctl) != nctl or ctl[:4] != bytes.fromhex('34127698'): print(f'[RED] capture {nm}: truncated', flush=True); continue
        if hashlib.sha256(ctl + code).hexdigest()[:16] != nm[:16]: print(f'[RED] capture {nm}: its content does not hash to its name', flush=True); continue
        st = 'cs' if code[:4] == bytes.fromhex('79563412') else SPH_STAGE.get(struct.unpack_from('<I', code, 0x30)[0] >> 10 & 0xf) if code[:4] == bytes.fromhex('78563412') and len(code) > 0x80 else None
        if not st: print(f'[RED] capture {nm}: no stage in its code area header', flush=True); continue
        rec = bytearray(b'BTCDBTCD' + bytes(0x30)); struct.pack_into('<2I', rec, 0x28, len(ctl), len(code)); rec += code + ctl
        if rec.find(bytes.fromhex('34127698')) != 0x38 + len(code): print(f'[RED] capture {nm}: the control magic appears in its code area', flush=True); continue   # job_for splits there
        out[nm[:16]] = (st, bytes(rec))
    return out

def vertex_ab(key, code, ctl):   # dmsh_build.py vertex_ab: a VertexA + VertexB program merged as Ryujinx does
    if len(code) < 0x80 or len(ctl) < 0x760 or code[:4] != bytes.fromhex('78563412'): return None
    w0 = struct.unpack_from('<I', code, 0x30)[0]
    if w0 & 0x1f != 1 or (w0 >> 10) & 0xf != 0: return None
    a_sph, a_len, _, b_sph, b_len, _ = struct.unpack_from('<6I', ctl, 0x748)
    if not any((a_sph, a_len, b_sph, b_len)): return None
    bw0 = struct.unpack_from('<I', code, b_sph)[0] if 0x80 <= b_sph <= len(code) - 0x50 else 0
    if a_sph != 0x30 or b_sph != struct.unpack_from('<I', ctl, 0x700)[0] + 0x30 or bw0 & 0x1f != 1 or (bw0 >> 10) & 0xf != 1 or (a_len - 0x50) % 32 or (b_len - 0x50) % 32 or b_sph + b_len > len(code):
        return None
    sa, sb = list(struct.unpack_from('<20I', code, a_sph)), list(struct.unpack_from('<20I', code, b_sph))
    sph = [sb[0] | sa[0] & ~(0xf << 10)] + [max(sa[i] & 0xffffff, sb[i] & 0xffffff) | sb[i] & ~0xffffff for i in (1, 2, 3)] + [sb[4]] + [sa[i] | sb[i] for i in range(5, 20)]
    av = bytearray(code[a_sph + 0x50:a_sph + a_len]); b = code[b_sph + 0x50:b_sph + b_len]
    for o in range(0, len(av), 8):
        if o % 32 == 0: continue
        ins = struct.unpack_from('<Q', av, o)[0]
        if ins >> 52 == 0xe30 and ins & 0x1f == 0xf: struct.pack_into('<Q', av, o, 0xe24 << 52 | ((len(av) - (o + 8)) & 0xffffff) << 20 | ins & 0xfffff)
    return code[:0x30] + struct.pack('<20I', *sph) + bytes(av) + b, code[b_sph + b_len:]

def xfb_layout(key, ctl):
    """A vertex shader's transform feedback as its control section declares it (where the NVN driver reads it; dmsh_build.py tf_layout reads the one-output form): +0x6dc u16 stride of
    each buffer, +0x6e8 u8 number of outputs it captures, +0xdc + 0x80 b those outputs (0x20 + n = generic output n), +0x4dc + 0x80 b their component counts (u8 each); the outputs
    follow each other in the buffer (up to 9 outputs interleaved in one buffer, stride 144, in the game it was found with). → the translator's job "xfb": per buffer None or
    {stride, words}, words = the output word at each 4-byte position (Maxwell's numbering, 0x20 + 4 n + component); None without feedback or in a form not known"""
    # An NVN2 control section is 0x48 bytes at its shortest (dmsh_ampere), and its transform feedback is not laid out
    # at these Maxwell offsets at all: reading +0x6dc there ran past a 224-byte section. A Switch 2 shader is
    # translated without capture (the same answer as "feedback in a form not known").
    if len(ctl) < 0x6ec: return None
    strides = struct.unpack_from('<4H', ctl, 0x6dc)
    if not any(strides): return None
    out = []
    for b in range(4):
        if not strides[b]: out.append(None); continue
        n = ctl[0x6e8 + b]; outs, comps = ctl[0xdc + 0x80 * b:0xdc + 0x80 * b + n], ctl[0x4dc + 0x80 * b:0x4dc + 0x80 * b + n]
        words = [0x20 + 4 * (o - 0x20) + c for o, k in zip(outs, comps) for c in range(k)]
        if not n or any(not 0x20 <= o < 0x40 for o in outs) or any(not 1 <= k <= 4 for k in comps) or 4 * len(words) != strides[b]:
            print(f'[RED] {key}: transform feedback buffer {b} in a form not known (stride {strides[b]}, outputs {list(outs)}, components {list(comps)}): translated without capture', flush=True)
            return None
        out.append({'stride': strides[b], 'words': words})
    return out

def job_for(key, stage, rec, w):   # dmsh_build.py job_for; transform feedback is captured natively (xfb_layout)
    ci = rec.find(bytes.fromhex('34127698')); code = rec[0x38:ci]
    # A Switch 2 (NVN2) control section has version 0xc9 and lays its code area out at +0x44 (dmsh_ampere.code_len),
    # not at the Maxwell section's +0x700 pair: reading +0x700 there ran past a record as short as 0x318 bytes
    # (struct.error "requires a buffer of at least 3392 bytes"). dmsh_build.job_for's NVN2 branch is followed here:
    # the code is Ampere, which the translator reads only when the job says arch sm86 (Program.cs: TranslationFlags.
    # Ampere); without it every Ampere shader failed with IndexOutOfRangeException (2,974 of 2,976, measured). The c1
    # segment lies between +0x40 (the instruction length rounded to 0x100) and +0x44 (the code area's).
    ctl = rec[ci:]
    nvn2 = len(ctl) >= 0x48 and ctl[:4] == bytes.fromhex('34127698') and ctl[4:8] == b'\xc9\0\0\0'
    extra = {}
    if nvn2:
        c1 = dmsh_ampere.c1_segment(ctl, code)
        code = code[:dmsh_ampere.inst_len(ctl)]
        extra['arch'] = 'sm86'
        if stage == 'cs':   # compute lays out c[0] per shader: the push-block words, then the uniform/storage/texture table counts
            push = [4 * words for words in ctl[0xa9:0xb1]]
            extra['nvn2_cs'] = [*ctl[0xb1:0xb4], struct.unpack_from('<H', ctl, 0xba)[0], push[0], *ctl[0xb4:0xb6], *push[1:]]
        if stage in ('ts', 'ms'):
            # A task or mesh shader is translated as compute, its stage memory in shared memory; the Vulkan backend draws
            # it with a mesh pipeline, so the code keeps the whole SPH-less body (dmsh_build's Metal wrapper is not used).
            code = code[0x80:]
            stage = 'cs'
    else:
        c1o, c1t = struct.unpack_from('<2I', rec, ci + 0x700)
        c1 = rec[0x38 + c1o:0x38 + c1t]
    ab = vertex_ab(key, code, rec[ci:]) if stage == 'vs' else None
    if ab: code, c1 = ab
    if not nvn2 and stage != 'cs': code = code[0x30:]
    elif not nvn2 and code[:4] == bytes.fromhex('79563412'): code = code[0x100:]
    cp = os.path.join(w, key + '.bin'); open(cp, 'wb').write(code)
    xfb = xfb_layout(key, ctl) if stage == 'vs' else None
    j = {'key': key, 'stage': stage, 'code': cp, 'tex': {}, 'img': {}, 'attr': {}, 'fout': {}, 'c1': c1.hex(), 'debug': False, 'reduced': True, 'sb_align': SB_ALIGN, 'gs_passthrough': False, **({'xfb': xfb} if xfb else {}), **extra}
    if key in FACTS: j.update(FACTS[key])
    else: j['no_facts'] = True
    return j, c1

# ---- SPIR-V reflection: descriptor bindings with the translator's names, decoded as dmsh_build.py reflect decodes the MSL names ----
OP_NAME, OP_DECORATE, OP_VARIABLE, OP_TYPE_POINTER, OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY, OP_TYPE_IMAGE, OP_TYPE_SAMPLED_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_STRUCT, OP_CONSTANT, OP_EXECUTION_MODE = 5, 71, 59, 32, 28, 29, 25, 27, 26, 30, 43, 16
DEC_BINDING, DEC_SET, DEC_BLOCK, DEC_BUFFER_BLOCK, DEC_NONWRITABLE = 33, 34, 2, 3, 24
SC_UNIFORM_CONSTANT, SC_UNIFORM, SC_STORAGE_BUFFER = 0, 2, 12
def spirv_bindings(spv):
    w = struct.unpack(f'<{len(spv) // 4}I', spv)
    names, deco, types, consts, vars_ = {}, collections.defaultdict(dict), {}, {}, []
    i = 5
    while i < len(w):
        n, op = w[i] >> 16, w[i] & 0xffff; ins = w[i:i + n]
        if op == OP_NAME: names[ins[1]] = bytes(struct.pack(f'<{n - 2}I', *ins[2:])).split(b'\0')[0].decode()
        elif op == OP_DECORATE: deco[ins[1]][ins[2]] = ins[3] if n > 3 else 1
        elif op in (OP_TYPE_POINTER,): types[ins[1]] = ('ptr', ins[2], ins[3])
        elif op == OP_TYPE_ARRAY: types[ins[1]] = ('array', ins[2], ins[3])
        elif op == OP_TYPE_RUNTIME_ARRAY: types[ins[1]] = ('rarray', ins[2])
        elif op == OP_TYPE_IMAGE: types[ins[1]] = ('image', ins[3], ins[7], ins[5], ins[6], ins[8])   # dim, sampled (1 sampled, 2 storage), arrayed, multisampled, image format
        elif op == OP_TYPE_SAMPLED_IMAGE: types[ins[1]] = ('sampled', ins[2])
        elif op == OP_TYPE_SAMPLER: types[ins[1]] = ('sampler',)
        elif op == OP_TYPE_STRUCT: types[ins[1]] = ('struct',)
        elif op == OP_CONSTANT and n == 4: consts[ins[2]] = ins[3]
        elif op == OP_VARIABLE: vars_.append((ins[2], ins[1], ins[3]))   # id, pointer type, storage class
        i += n
    out = []
    for vid, pt, sc in vars_:
        d = deco.get(vid, {})
        if DEC_BINDING not in d: continue
        t = types.get(types[pt][2]) if pt in types else None; tid = types[pt][2] if pt in types else None
        count = 1
        while t and t[0] in ('array', 'rarray'):
            count = consts.get(t[2], 1) if t[0] == 'array' else 0; tid = t[1]; t = types.get(tid)
        if sc == SC_UNIFORM: dt = 'ssbo' if deco.get(tid, {}).get(DEC_BUFFER_BLOCK) else 'ubo'
        elif sc == SC_STORAGE_BUFFER: dt = 'ssbo'
        elif t and t[0] == 'sampled': dt = 'tbuf' if types.get(t[1], ('',))[1:2] == (5,) else 'sampled'   # Dim 5 = Buffer: a uniform texel buffer
        elif t and t[0] == 'image': dt = 'storage_tbuf' if t[1] == 5 and t[2] == 2 else 'storage' if t[2] == 2 else 'tbuf' if t[1] == 5 else 'image'
        elif t and t[0] == 'sampler': dt = 'sampler'
        else: dt = '?'
        img = t if t and t[0] == 'image' else types.get(t[1]) if t and t[0] == 'sampled' else None
        out.append({'name': names.get(vid, ''), 'set': d.get(DEC_SET, 0), 'binding': d[DEC_BINDING], 'type': dt, 'count': count,
                    'dim': img[1] if img else None, 'arrayed': img[3] if img else 0, 'ms': img[4] if img else 0, 'fmt': img[5] if img else 0})
    local = None
    i = 5
    scalars = {}   # type id → ('f' | 'i' | 'u')
    while i < len(w):
        n, op = w[i] >> 16, w[i] & 0xffff
        if op == OP_EXECUTION_MODE and w[i + 2] == 17: local = list(w[i + 3:i + 6])   # LocalSize
        elif op == 21: scalars[w[i + 1]] = 'i' if w[i + 3] else 'u'                  # OpTypeInt width signedness
        elif op == 22: scalars[w[i + 1]] = 'f'                                        # OpTypeFloat
        elif op == 23: scalars[w[i + 1]] = scalars.get(w[i + 2], 'f')                 # OpTypeVector: its component's kind
        i += n
    # the stage's interface: Input (1) / Output (3) variables with a Location → masks of all, signed integer and unsigned integer locations
    io = {1: [0, 0, 0], 3: [0, 0, 0]}
    for vid, pt, sc in vars_:
        if sc not in io or 30 not in deco.get(vid, {}): continue   # 30 = Location
        loc = deco[vid][30]
        if loc >= 32: continue
        t = types.get(pt); tid = t[2] if t else None
        while tid in types and types[tid][0] in ('array', 'rarray'): tid = types[tid][1]
        k = scalars.get(tid, 'f')
        io[sc][0] |= 1 << loc
        if k == 'i': io[sc][1] |= 1 << loc
        if k == 'u': io[sc][2] |= 1 << loc
    return out, local, io


# The translator numbers bindings from 1 and gives a pool array (a texture or sampler handle it cannot trace to one slot) the whole ID range as its length
# (Program.cs QueryTextureArrayLengthFromPool: 1 << 20 textures, 1 << 12 samplers), so its counter runs past 0x100000 and every binding allocated after it is a
# number the backend cannot hold: dmsv_bind.binding is 16 bits (gfx_vk.h). Ocarina of Time's fp_c4 came out as 1052699 (0x10101B) and aborted the bundle build.
# The numbers are only names a shader's own set layout and its draws agree on - nothing reads the translator's values - so compact them to 0..n-1 in first-use
# order and rewrite the SPIR-V's Binding decorations the same way; spv_remap_bindings does that, and the set layout (gfx_vk_shader.c) then matches the module.
def compact_bindings(binds):
    """Renumber binds' bindings to 0..n-1 in first-use order, in place; returns {old number: new number} for spv_remap_bindings."""
    remap = {}
    for e in binds:
        b = e['binding']
        if b not in remap: remap[b] = len(remap)
        e['binding'] = remap[b]
    return remap


def spv_remap_bindings(spv, remap):
    """Rewrite every OpDecorate Binding through remap (compact_bindings' map). A shader with nothing to rename comes back as it is."""
    if all(k == v for k, v in remap.items()): return spv
    words = struct.unpack(f'<{len(spv) // 4}I', spv)
    out = bytearray(spv)
    i = 5
    while i < len(words):
        n, op = words[i] >> 16, words[i] & 0xffff
        if not n or i + n > len(words): break
        if op == OP_DECORATE and n >= 4 and words[i + 2] == DEC_BINDING and words[i + 3] in remap:
            struct.pack_into('<I', out, (i + 3) * 4, remap[words[i + 3]])
        i += n
    return bytes(out)


def spv_cap_pool_arrays(spv, binds, tex_cap=1024, samp_cap=256):
    """Cap full-pool bindless OpTypeArray lengths (e.g. 1<<20 / 4096) to fit dmsv_bind u16 and Vulkan limits."""
    caps = {}
    for e in binds:
        k = e.get('kind')
        if k in ('tex_pool', 'img_pool') and e['count'] > tex_cap:
            caps[e['binding']] = tex_cap
            e['count'] = tex_cap
        elif k == 'samp_pool' and e['count'] > samp_cap:
            caps[e['binding']] = samp_cap
            e['count'] = samp_cap
    if not caps:
        return spv
    words = list(struct.unpack(f'<{len(spv) // 4}I', spv))
    deco, types, vars_pos = {}, {}, {}
    u32_type = None
    fn_pos = len(words)
    i = 5
    while i < len(words):
        n, op = words[i] >> 16, words[i] & 0xffff
        if not n or i + n > len(words): break
        if op == 54 and fn_pos == len(words): fn_pos = i
        elif op == OP_DECORATE and n >= 4 and words[i + 2] == DEC_BINDING: deco[words[i + 1]] = words[i + 3]
        elif op == 21 and n == 4 and words[i + 2] == 32 and words[i + 3] == 0: u32_type = words[i + 1]
        elif op == OP_TYPE_POINTER: types[words[i + 1]] = ('ptr', words[i + 3], i)
        elif op == OP_TYPE_ARRAY: types[words[i + 1]] = ('array', words[i + 2], i)
        elif op == OP_VARIABLE: vars_pos[words[i + 2]] = words[i + 1]
        i += n
    if u32_type is None:
        return spv
    bound = words[3]
    extra = []
    for vid, bnum in deco.items():
        if bnum not in caps or vid not in vars_pos:
            continue
        pt = types.get(vars_pos[vid])
        if not pt or pt[0] != 'ptr':
            continue
        arr = types.get(pt[1])
        if not arr or arr[0] != 'array':
            continue
        cid = bound
        bound += 1
        extra.extend([4 << 16 | OP_CONSTANT, u32_type, cid, caps[bnum]])
        words[arr[2] + 3] = cid
    if not extra:
        return spv
    words[3] = bound
    words[fn_pos:fn_pos] = extra
    return struct.pack(f'<{len(words)}I', *words)

# Handle decoding: as dmsh_build.py decode_tex / decode_ubo_tex / reflect (names: <stage>_t<type>_cb<slot>_<handle>, <stage>_c<n>, <stage>_s<n>, <stage>_i…)
TEX_BASE, IMG_BASE, IMG_SLOTS, SEPTEX_BASE, SEPTEX_SLOT0, SAMP_BASE = 0x20, 0x120, 8, 0x168, 128, 0x568
SSBO = {'vs': 0x110, 'cs': 0x310, 'ps': 0x510}
def classify(stage, b, res):
    nm = b['name']; e = dict(b)
    m = re.fullmatch(r'[a-z]+_c(\d+)', nm)
    if m:
        n = int(m.group(1))
        e.update(kind='cbuf', reg=n - 3) if 3 <= n <= 16 else e.update(kind='c1' if n == 1 else 'drvcb', bank=n); return e
    if nm == 'support_buffer': e.update(kind='support'); return e
    m = re.fullmatch(r'[a-z]+_s(\d+)', nm)
    if m:
        idx = int(m.group(1)); sb = sorted(res.get('sbufs', []), key=lambda x: x['binding'])
        s = sb[idx] if idx < len(sb) else None; off = s['cb_offset'] * 4 if s and s['cb_slot'] == 0 else None; base = SSBO.get(stage)
        e.update(kind='sbuf', rw=bool(s and s['flags'] & 1))
        if stage == 'cs' and off is not None and 0x210 <= off < 0x310 and (off - 0x210) % 16 == 0: e.update(kind='ubo_ptr', reg=(off - 0x210) // 16)
        elif s and s['cb_slot'] >= 3: e.update(kind='sbuf_ubo', reg=s['cb_slot'] - 3, off=s['cb_offset'] * 4)
        else: e['reg'] = (off - base) // 16 if off is not None and base is not None and 0 <= off - base < 0x100 and (off - base) % 16 == 0 else None
        return e
    # Textures and images, named by the translator <stage>_<t|i><type>_<cb<slots>|tcb>_<handle> (dmsh_build.py decode_tex / decode_ubo_tex): tcb = the driver's handle table c2;
    # cb<slots> = texture buffer slot in the low 16 bits, sampler buffer slot + 1 in the high 16 bits. Handle: word offsets o0 (bits 0-13), o1 (14-27), type (28-31):
    # 0 one combined handle (the sampler is the texture handle's high bits), 1 the sampler handle in another word, 3 a constant sampler ID in o1.
    # Vulkan binds each as a combined image sampler: 'tex' / 'tbuf' slots name the texture, samp_* where the sampler comes from.
    m = re.match(r'[a-z]+_s_cb0_([0-9A-F]+)', nm)
    if m:
        e.update(kind='samp_pool'); return e
    m = re.match(r'[a-z]+_([ti])\w*?_(?:cb(\d+)|tcb)_([0-9A-F]+)', nm)
    if m:
        kind = m.group(1); slots = int(m.group(2)) if m.group(2) else -1; h = int(m.group(3), 16)
        tb = (slots & 0xffff) if slots >= 0 else 2; sb = ((slots >> 16) - 1) if slots >= 0 and (slots >> 16) else tb
        if tb == 0:
            e.update(kind='img_pool' if kind == 'i' else 'tex_pool'); return e
        o0, o1, ty = h & 0x3fff, (h >> 14) & 0x3fff, h >> 28
        if tb == 2:   # the driver's handle table c2
            def slot(word, base, cb_): return (word * 4 - base) // 8 if cb_ == 2 and word * 4 >= base and (word * 4 - base) % 8 == 0 else None
            words = [o0] + ([o1] if ty else [])
            if kind == 'i':
                e.update(kind='img', reg=next((slot(x, IMG_BASE, tb) for x in words if IMG_BASE <= x * 4 < IMG_BASE + 8 * IMG_SLOTS and slot(x, IMG_BASE, tb) is not None), None))
                if b['type'] == 'storage_tbuf': e['kind'] = 'img_tbuf'
                return e
            if b['count'] > 1 or b['count'] == 0:   # an array of c2 handles indexed at run time: element k = the handle at off + 8k
                e.update(kind='tex_c2a', off=o0 * 4 if ty == 0 else None); return e
            tw = [o0] if ty == 3 else words
            t = next((v for x in tw if (v := slot(x, TEX_BASE, tb)) is not None and x * 4 < SEPTEX_BASE), None)
            if t is None: t = next((SEPTEX_SLOT0 + v for x in tw if (v := slot(x, SEPTEX_BASE, tb)) is not None and x * 4 < SAMP_BASE), None)
            e.update(kind='tbuf' if b['type'] == 'tbuf' else 'tex', reg=t)
            if ty == 3: e['samp_id'] = o1
            elif ty: e['samp'] = next((slot(x, SAMP_BASE, sb) for x in words if x * 4 >= SAMP_BASE and slot(x, SAMP_BASE, sb) is not None), None)
            else: e['samp_tex'] = True   # the sampler ID is in the same handle as the texture
            if t is not None and e['kind'] == 'tex' and t in set(res.get('fetch1d', ())): e['fetch1d'] = True
            return e
        if 3 <= tb <= 16 and ty in (0, 1, 3) and not (ty == 1 and not 3 <= sb <= 16):   # bindless: the handle is in the game's own uniform buffer
            e.update(kind=('img_ubo' if kind == 'i' else 'tbuf_ubo' if b['type'] == 'tbuf' else 'tex_ubo'), reg=tb - 3, off=o0 * 4)
            if ty == 3: e['samp_id'] = o1
            elif ty == 1: e['samp_ubo'] = [sb - 3, o1 * 4]
            return e
    e.update(kind='?'); return e

# Binary reflection (dm/android/gfx_vk.h dmsv_refl / dmsv_bind): header {u32 nbind, u32 c1_len, u32 local[3]}, nbind × 20-byte bindings, then c1.
# binding: u8 kind, u8 desc (descriptor type), u8 dim (SPIR-V Dim, 0xff none), u8 flags (1 arrayed, 2 multisampled, 4 written), u16 binding, u16 count,
#          i16 reg, u8 samp (sampler source), u8 fmt (SPIR-V image format), i32 off, i32 samp_arg
KIND = {'support': 0, 'cbuf': 1, 'c1': 2, 'drvcb': 3, 'sbuf': 4, 'ubo_ptr': 5, 'sbuf_ubo': 6, 'tex': 7, 'tbuf': 8, 'img': 9, 'img_tbuf': 10, 'tex_c2a': 11,
        'tex_ubo': 12, 'tbuf_ubo': 13, 'img_ubo': 14, 'tex_pool': 15, 'samp_pool': 16, 'img_pool': 17, '?': 255}
DESC = {'ubo': 0, 'ssbo': 1, 'sampled': 2, 'storage': 3, 'tbuf': 4, 'storage_tbuf': 5, 'image': 6, 'sampler': 7, '?': 255}
SAMP_NONE, SAMP_TEX, SAMP_SLOT, SAMP_ID, SAMP_UBO = 0, 1, 2, 3, 4
kinds_all = collections.Counter()
def refl_bin(binds, c1, local):
    out = [struct.pack('<5I', len(binds), len(c1), *(list(local) + [1, 1, 1])[:3])]
    for e in binds:
        kind = KIND.get(e['kind'], 255)
        reg = e.get('reg'); reg = -1 if reg is None else reg
        if e['kind'] == 'drvcb': reg = e.get('bank', 0)
        off = e.get('off') if e.get('off') is not None else -1
        samp, sarg = SAMP_NONE, 0
        if e.get('samp_tex'): samp = SAMP_TEX
        elif e.get('samp') is not None: samp, sarg = SAMP_SLOT, e['samp']
        elif e.get('samp_id') is not None: samp, sarg = SAMP_ID, e['samp_id']
        elif e.get('samp_ubo'): samp, sarg = SAMP_UBO, e['samp_ubo'][0] | e['samp_ubo'][1] << 8
        flags = (1 if e.get('arrayed') else 0) | (2 if e.get('ms') else 0) | (4 if e.get('rw') else 0) | (8 if e.get('fetch1d') else 0)
        try:
            out.append(struct.pack('<BBBBHHhBBii', kind, DESC.get(e['type'], 255), 0xff if e.get('dim') is None else e['dim'], flags, e['binding'], e['count'],
                                   reg, samp, e.get('fmt') or 0, off, sarg))
        except struct.error as ex:
            raise SystemExit(f'[refl_bin] {ex}: kind={e["kind"]} type={e.get("type")} binding={e.get("binding")} count={e.get("count")} reg={reg} '
                             f'samp={samp} sarg={sarg} off={off} fmt={e.get("fmt")} dim={e.get("dim")} name={e.get("name")} set={e.get("set")}') from None
    return b''.join(out) + bytes(c1)

def main():
    loc = {}
    for ln in open(MAP, encoding='utf-8'):
        c = ln.rstrip('\n').split('\t')
        if len(c) > 4 and c[0].endswith('.bin'): loc.setdefault(c[3], (c[0], int(c[1])))
    cap = {k: v for k, v in captured(a.capture).items() if k not in loc}
    if cap: print(f'{len(cap)} shaders captured at run time: {" ".join(f"{k} ({st})" for k, (st, _) in sorted(cap.items()))}', flush=True)
    keys = sorted(k for k in (a.keys.split(',') if a.keys else [*loc, *cap]) if k in loc or k in cap)
    packs = {}
    w = tempfile.mkdtemp(prefix='shvk_', dir=os.environ.get('WORK'))
    jobs, c1s, stages = {}, {}, {}
    for k in keys:
        if k in cap: stages[k], rec = cap[k]
        else:
            name, idx = loc[k]
            if name not in packs: packs[name] = records(open(os.path.join(a.pkg, name), 'rb').read())
            stages[k], rec = name[:2], packs[name][idx]
        jobs[k], c1s[k] = job_for(k, stages[k], rec, w)
        # job_for translates a task or mesh shader as compute and reports that in the job, but the stage recorded here is
        # still the package's 'ts'/'ms' prefix: STAGES has no entry for either, so the bundle header called both VERTEX
        # while the module kept its MeshShadingNV capability - a vertex shader that declares mesh shading, which the
        # Maleoon driver's compiler met with "LLVM ERROR: Cannot select: intrinsic
        # %llvm.hivoyager.group.non.uniform.shuffle" and the process died (Fast Fusion, measured). The stage the backend
        # replays is the one job_for produced.
        stages[k] = jobs[k]['stage']
    chunks = [keys[i::a.jobs] for i in range(a.jobs) if keys[i::a.jobs]]
    def xl(ch):
        jp = os.path.join(w, f'job_{abs(hash(ch[0]))}.json'); json.dump([jobs[k] for k in ch], open(jp, 'w'))
        return subprocess.run([a.dotnet, XLATE_DLL, jp, w], capture_output=True, text=True, errors='replace')
    print(f'translating {len(keys)} shaders in {len(chunks)} batches ...', flush=True)
    with cf.ThreadPoolExecutor(len(chunks)) as ex: rs = list(ex.map(xl, chunks))
    errs = collections.Counter()
    for r in rs:
        for ln in r.stderr.splitlines():
            if ln.strip(): errs[ln.strip()[:120]] += 1
    entries, fails = [], collections.Counter()
    for k in keys:
        spv_p, res_p = os.path.join(w, k + '.spv'), os.path.join(w, k + '.res.json')
        if not os.path.exists(spv_p): fails['no output'] += 1; continue
        # Maleoon (Huawei) GPUs: the driver's LLVM backend cannot select the subgroup intrinsics its own SPIR-V front end
        # emits, so the pipeline dies with "LLVM ERROR: Cannot select: intrinsic %llvm.hivoyager.group.non.uniform.shuffle"
        # the moment a shader using them is bound (Fast Fusion, measured: 146 of 2,914 shaders carry Shuffle/Ballot, 111
        # vertex and 35 pixel). Treating the subgroup as one lane is exact for the pattern these shaders use - a value
        # shuffled from a lane into all, a ballot of the active lanes - and it is the same rewrite dmsh_build.py applies
        # to Metal vertex functions (spv_single_lane). Shaders it cannot cover are left as they are and reported.
        if SINGLE_LANE and spv_single_lane(spv_p): fails['subgroup as one lane'] += 1
        spv = open(spv_p, 'rb').read(); res = json.load(open(res_p)) if os.path.exists(res_p) else {}
        binds, local, io = spirv_bindings(spv)
        st = stages[k]
        cl = [classify(st, b, res) for b in binds]
        for e in cl: kinds_all[e['kind']] += 1
        spv = spv_cap_pool_arrays(spv, cl)
        # the numbers the translator gave (past 16 bits once a pool array is among them) become 0..n-1; the module's decorations take the same numbers
        remap = compact_bindings(cl)
        if remap: spv = spv_remap_bindings(spv, remap)
        # header words 2-4: a compute shader's local size; a vertex shader's input locations (all, signed int, unsigned int); a pixel shader's output locations
        hdr3 = (local or jobs[k].get('local') or [1, 1, 1]) if st == 'cs' else io[1] if st == 'vs' else io[3] if st == 'ps' else [0, 0, 0]
        entries.append((int(k, 16), STAGES.get(st, 0), spv, refl_bin(cl, c1s[k], hdr3)))
    entries.sort(key=lambda e: e[0])
    hdr = struct.pack('<4sII', b'DMSV', 1, len(entries)); ent_sz = 32
    off = len(hdr) + ent_sz * len(entries); table, blobs = [], []
    for key, st, spv, refl in entries:
        table.append(struct.pack('<QIIIIII', key, st, off, len(spv), off + len(spv), len(refl), 0)); blobs += [spv, refl]; off += len(spv) + len(refl)
    with open(a.out, 'wb') as f: f.write(hdr + b''.join(table) + b''.join(blobs))
    print(f'{len(entries)} of {len(keys)} shaders → {a.out} ({off / 2**20:.1f} MB); failed: {dict(fails)}; binding kinds: {dict(kinds_all)}')
    for e, n in errs.most_common(8): print(f'  translator: {n:5d}  {e}')

main()
