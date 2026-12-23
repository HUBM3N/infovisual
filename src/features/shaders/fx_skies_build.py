#!/usr/bin/env python3
"""Rebuilds fx_skies.h: one ps_3_0 per shader sky in skies/*.hlsl, plus the upscale copy.

Run from the project root after any edit in skies/ or here:   python src/features/shaders/fx_skies_build.py
`--only aurora nebula` compiles just those and prints slot counts, writes nothing.

Every sky must fit 4096 slots (what NVIDIA / AMD dx9 drivers take); the build fails if one does not.
SKIES order = the number saved in configs: append only, never reorder.
"""
import concurrent.futures as cf, glob, os, re, subprocess, sys, tempfile

DIR = 'src/features/shaders/'
FXC = os.environ.get('FXC') or sorted(glob.glob('C:/Program Files (x86)/Windows Kits/10/bin/*/x64/fxc.exe'))[-1]
MAX_SLOTS = 4096

# file, function prefix, menu name, heavy (Auto quality draws it at half size)
SKIES = [
    ('aurora', 'BOR', 'Aurora', 0), ('nebula', 'NEB', 'Nebula', 0),
    ('star_nest', 'SN', 'Star nest', 0), ('purple_stars', 'PN', 'Purple stars', 0), ('spiral_galaxy', 'GX', 'Spiral galaxy', 0),
    ('black_hole', 'BHO', 'Black hole', 0), ('disk_black_hole', 'DB', 'Disk black hole', 0),
    ('twin_black_holes', 'BB', 'Twin black holes', 0), ('singularity', 'SIN', 'Singularity', 0), ('eclipse', 'CBH', 'Eclipse', 0),
    ('cyberwave', 'CYB', 'Cyberwave', 0), ('neon_waves', 'VTX', 'Neon waves', 0), ('prism_vortex', 'PRI', 'Prism vortex', 0),
    ('abstract_vortex', 'AVX', 'Abstract vortex', 0), ('purple_vortex', 'PVX', 'Purple vortex', 0),
    ('fractal_glow', 'FG', 'Fractal glow', 1), ('fire_nebula', 'CD', 'Fire nebula', 1),
    ('storm_tunnel', 'ST', 'Storm tunnel', 1), ('protean_clouds', 'PC', 'Blue clouds', 1),
    ('lightning_clouds', 'LT', 'Lightning clouds', 1), ('cloud_sea', 'HC', 'Cloud sea', 0), ('sharingan', 'SHA', 'Sharingan', 0),
]

# c0 = time, brightness, gamma light scale (ps c30.w)   c4..c7 = world rays through the quad corners tl tr bl br
MAIN = '''
float4 c0 : register(c0);
float4 c4 : register(c4);
float4 c5 : register(c5);
float4 c6 : register(c6);
float4 c7 : register(c7);
float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float3 ray = lerp(lerp(c4.xyz, c5.xyz, uv.x), lerp(c6.xyz, c7.xyz, uv.x), uv.y);
    float3 h = max(%s_EvaluateSky(normalize(ray), c0.x), 0.0) * c0.y;
    h = saturate((h * (2.51 * h + 0.03)) / (h * (2.43 * h + 0.59) + 0.14));             // aces, amphs' composite pass
    h = h <= 0.0031308 ? h * 12.92 : 1.055 * pow(abs(h), 1.0 / 2.4) - 0.055;            // linear -> srgb
    return float4(h * c0.z, 1.0);
}
'''
COPY = 'sampler2D s0 : register(s0); float4 main(float2 uv : TEXCOORD0) : COLOR0 { return float4(tex2Dlod(s0, float4(uv, 0, 0)).rgb, 1.0); }'

# The user's own sky (skyfile.cpp). skyfile_math.h PlaceUv is its twin. s0 = picture / a video's brightness, s1 = its colour
# c1 = 1 / span of a flat picture (0 = 360 panorama), video, y gain, y offset   c2 = r of v, g of u, g of v, b of u
FILE = '''
sampler2D s0 : register(s0);
sampler2D s1 : register(s1);
float4 c0 : register(c0);
float4 c1 : register(c1);
float4 c2 : register(c2);
float4 c4 : register(c4);
float4 c5 : register(c5);
float4 c6 : register(c6);
float4 c7 : register(c7);
float4 main(float2 at : TEXCOORD0) : COLOR0
{
    float3 d = normalize(lerp(lerp(c4.xyz, c5.xyz, at.x), lerp(c6.xyz, c7.xyz, at.x), at.y));
    float round = 0.5 - atan2(d.y, d.x) / 6.2831853, up = asin(clamp(d.z, -1.0, 1.0)), x = round * 2.0 - 1.0;
    float2 uv = c1.x > 0.0 ? float2(x > 0.5 ? 1.5 - x : x < -0.5 ? -0.5 - x : 0.5 + x, (1.5707963 - up) * c1.x) : float2(round, 0.5 - up / 3.14159265);
    float4 t = tex2Dlod(s0, float4(uv, 0, 0)), c = tex2Dlod(s1, float4(uv, 0, 0));
    float2 k = float2(c.r, c.a) - 128.0 / 255.0;                                       // A8L8: u in l, v in a
    float3 rgb = c1.y > 0.5 ? (t.r - c1.w) * c1.z + float3(c2.x * k.y, c2.y * k.x + c2.z * k.y, c2.w * k.x) : t.rgb;
    return float4(saturate(rgb) * (c0.y * c0.z), 1.0);
}
'''


def compile_one(job):
    name, src = job
    with tempfile.TemporaryDirectory() as tmp:
        f, o, a = (os.path.join(tmp, 's.' + e) for e in ('hlsl', 'cso', 'asm'))
        open(f, 'w', encoding='utf8').write(src)
        r = subprocess.run([FXC, '/nologo', '/T', 'ps_3_0', '/E', 'main', '/Fo', o, '/Fc', a, f], capture_output=True, text=True)
        if r.returncode:
            return name, None, '\n'.join(l for l in r.stderr.splitlines() if 'error' in l)
        slots = int(re.search(r'approximately (\d+)', open(a).read())[1])
        code = strip_comments(open(o, 'rb').read())
        return name, code, slots


def strip_comments(b):
    """Drops comment tokens (constant table, 0xFFFE) from d3d9 bytecode: not read by CreatePixelShader."""
    import struct
    t = struct.unpack('<%dI' % (len(b) // 4), b)
    out, i = [t[0]], 1
    while i < len(t):
        if t[i] & 0xFFFF == 0xFFFE: i += 1 + ((t[i] >> 16) & 0x7FFF); continue
        n = 0 if t[i] == 0x0000FFFF else (t[i] >> 24) & 0xF   # sm3 instruction length, end token has none
        out += t[i:i + 1 + n]; i += 1 + n
    return out


def build_header(jobs):
    """Compiles jobs in parallel -> C arrays k_<name>. Exits 1 when one fails or is too long."""
    bad, out = 0, []
    with cf.ThreadPoolExecutor(6) as ex:
        for name, code, info in ex.map(compile_one, jobs):
            ok = code is not None and info <= MAX_SLOTS
            bad += not ok
            print(f'{name:22} {info} slots {len(code) * 4 // 1024} KB' if ok else f'{name:22} FAIL {info}', flush=True)
            if ok:
                rows = (','.join('0x%x' % v for v in code[i:i + 12]) for i in range(0, len(code), 12))
                out.append(f'static const DWORD k_{name}[] = {{\n' + ',\n'.join(rows) + '};\n')
    if bad: sys.exit(1)
    return ''.join(out)


def main():
    os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..'))
    only = sys.argv[2:] if sys.argv[1:2] == ['--only'] else None
    pre = open(DIR + 'skies/prelude.hlsli', encoding='utf8').read()
    jobs = [('sky_' + f, pre + open(DIR + f'skies/{f}.hlsl', encoding='utf8').read() + MAIN % p) for f, p, _, _ in SKIES if not only or f in only]
    arrays = build_header(jobs if only else jobs + [('sky_copy', COPY), ('sky_file', FILE)])
    if only: return
    with open(DIR + 'fx_skies.h', 'w', newline='\n') as h:
        h.write('// GENERATED by fx_skies_build.py from skies/*.hlsl -- do not edit.\n#pragma once\n' + arrays)
        h.write('struct FxSky { const char* name; const DWORD* code; bool heavy; };\n')
        h.write('static const FxSky k_skies[] = {\n')
        for f, _, label, heavy in SKIES: h.write(f'    {{ "{label}", k_sky_{f}, {"true" if heavy else "false"} }},\n')
        h.write('};\n')
    print('wrote fx_skies.h', os.path.getsize(DIR + 'fx_skies.h') // 1024, 'KB')


if __name__ == '__main__': main()
