// Resolution spoofer, both passes. SOURCE OF RECORD for fx_res.h. ps_2_b: legal with res_spoof.cpp's XYZRHW quad.
// Rebuild after any edit: bash src/features/shaders/fx_res_build.sh
sampler2D src  : register(s0);
float4    size : register(c0);   // xy source size, zw 1 / source size
float4    foot : register(c1);   // xy source size / target size: one target pixel in source texels

// Screen -> spoofed res, POINT sampler: exact mean of the source texels a target pixel covers (a mip chain
// lands near half the asked res). 8 taps an axis = exact up to 7x smaller.
static const float4 k_i[2] = { float4(0, 1, 2, 3), float4(4, 5, 6, 7) };
float4 down(float2 uv : TEXCOORD0) : COLOR
{
    float2 lo = uv * size.xy - foot.xy * 0.5, hi = lo + foot.xy, b = floor(lo + 0.001);
    float4 tx[2], ty[2], wx[2], wy[2];   // texel coords + overlap per axis
    int i, j;
    for (i = 0; i < 2; ++i) {
        float4 x = b.x + k_i[i], y = b.y + k_i[i];
        wx[i] = saturate(min(hi.x, x + 1) - max(lo.x, x));
        wy[i] = saturate(min(hi.y, y + 1) - max(lo.y, y));
        tx[i] = (x + 0.5) * size.z;
        ty[i] = (y + 0.5) * size.w;
    }
    float4 sum = 0;
    [unroll(8)] for (j = 0; j < 8; ++j)
        [unroll(8)] for (i = 0; i < 8; ++i)
            sum += tex2D(src, float2(tx[i / 4][i % 4], ty[j / 4][j % 4])) * (wx[i / 4][i % 4] * wy[j / 4][j % 4]);
    return sum / (dot(wx[0] + wx[1], 1) * dot(wy[0] + wy[1], 1));
}

// Spoofed res -> screen, LINEAR sampler: every texel a solid block, blended only in the one screen pixel
// its border falls in. Plain bilinear smears whole texels, plain point gives uneven blocks that crawl.
float4 up(float2 uv : TEXCOORD0) : COLOR
{
    float2 p = uv * size.xy, e = floor(p + 0.5);
    return tex2D(src, (e - 0.5 + saturate((p - e) / foot.xy + 0.5)) * size.zw);
}
