// =============================================================================
// [4] Disk Black Hole  (from disk_blackhole.hlsl)
// =============================================================================
float DB_Param(int i)
{
    if (i == 0) return PackSlider(1, 0.0, 1.0, 3.0); // Speed
    if (i == 1) return PackSlider(2, 0.2, 1.0, 4.0); // Brightness
    return 0.0;
}

// =============================================================================
// Disk Black Hole - Sky Shader for Starline
// Port of the classic Shadertoy "black hole with accretion disk" shader.
// Camera, rotation, disk and lensing exactly as in the original (mouse at rest).
// Changes: the nebula texture (iChannel0) is replaced by procedural noise
//          (Starline has no textures); the screen ray is taken from the view
//          direction so the scene wraps all the way around you.
// =============================================================================

static const float DB_DB_SPEED = 3.0;    // disk rotation speed
static const float DB_DB_STEPS = 12.0;   // disk texture layers
static const float DB_DB_SIZE  = 0.3;    // size of BH

float DB_DbHash1(float x) { return frac(sin(x) * 152754.742); }
float DB_DbHash2(float2 x) { return DB_DbHash1(x.x + DB_DbHash1(x.y)); }

float DB_DbValue(float2 p, float f)   // value noise
{
    float bl = DB_DbHash2(floor(p * f + float2(0.0, 0.0)));
    float br = DB_DbHash2(floor(p * f + float2(1.0, 0.0)));
    float tl = DB_DbHash2(floor(p * f + float2(0.0, 1.0)));
    float tr = DB_DbHash2(floor(p * f + float2(1.0, 1.0)));
    float2 fr = frac(p * f);
    fr = (3.0 - 2.0 * fr) * fr * fr;
    float b = lerp(bl, br, fr.x);
    float t = lerp(tl, tr, fr.x);
    return lerp(b, t, fr.y);
}

// stand-in for the colored nebula texture lookup texture(iChannel0, uv)
float3 DB_DbNebulaTex(float2 uv)
{
    float3 c = float3(0.0, 0.0, 0.0);
    float a = 0.5;
    float f = 4.0;
    [unroll]
    for (int i = 0; i < 4; i++)
    {
        c += a * float3(DB_DbValue(uv, f), DB_DbValue(uv + 17.3, f), DB_DbValue(uv + 41.7, f));
        f *= 2.0;
        a *= 0.5;
    }
    return saturate(c * 1.7 - 0.38);
}

float3 DB_DbBackground(float3 ray)
{
    float2 uv = ray.xy;
    if (abs(ray.x) > 0.5)
        uv.x = ray.z;
    else if (abs(ray.y) > 0.5)
        uv.y = ray.z;

    float brightness = DB_DbValue(uv * 3.0, 100.0);   // (poor quality) "stars" from value noise
    float color = DB_DbValue(uv * 2.0, 20.0);
    brightness = pow(brightness, 256.0);
    brightness = saturate(brightness * 100.0);
    float3 stars = brightness * lerp(float3(1.0, 0.6, 0.2), float3(0.2, 0.6, 1.0), color);

    float3 neb = DB_DbNebulaTex(uv * 1.5);
    neb += neb.xxx + neb.yyy + neb.zzz;   // average color
    neb *= 0.25;
    neb *= neb;
    neb *= neb;
    neb *= neb;
    neb *= neb;
    return neb + stars;
}

float4 DB_DbRaymarchDisk(float3 ray, float3 zeroPos, float iTime)
{
    float3 position = zeroPos;
    float lengthPos = length(position.xz);
    float dist = min(1.0, lengthPos * (1.0 / DB_DB_SIZE) * 0.5) * DB_DB_SIZE * 0.4 * (1.0 / DB_DB_STEPS) / max(abs(ray.y), 1e-5);

    position += dist * DB_DB_STEPS * ray * 0.5;

    float2 deltaPos;
    deltaPos.x = -zeroPos.z * 0.01 + zeroPos.x;
    deltaPos.y = zeroPos.x * 0.01 + zeroPos.z;
    deltaPos = normalize(deltaPos - zeroPos.xz);

    float parallel = dot(ray.xz, deltaPos);
    parallel /= sqrt(max(lengthPos, 1e-6));
    parallel *= 0.5;
    float redShift = parallel + 0.3;
    redShift *= redShift;
    redShift = saturate(redShift);

    float disMix = saturate((lengthPos - DB_DB_SIZE * 2.0) * (1.0 / DB_DB_SIZE) * 0.24);
    float3 insideCol = lerp(float3(1.0, 0.8, 0.0), float3(0.5, 0.13, 0.02) * 0.2, disMix);
    insideCol *= lerp(float3(0.4, 0.2, 0.1), float3(1.6, 2.4, 4.0), redShift);
    insideCol *= 1.25;
    redShift += 0.12;
    redShift *= redShift;

    float4 o = float4(0.0, 0.0, 0.0, 0.0);
    float rot = fmod(iTime * DB_DB_SPEED, 8192.0);
    float sr = sin(rot), cr = cos(rot);

    [loop]
    for (float i = 0.0; i < DB_DB_STEPS; i++)
    {
        position -= dist * ray;

        float intensity = saturate(1.0 - abs((i - 0.8) * (1.0 / DB_DB_STEPS) * 2.0));
        float lp = length(position.xz);
        float distMult = 1.0;
        distMult *= saturate((lp - DB_DB_SIZE * 0.75) * (1.0 / DB_DB_SIZE) * 1.5);
        distMult *= saturate((DB_DB_SIZE * 10.0 - lp) * (1.0 / DB_DB_SIZE) * 0.20);
        distMult *= distMult;

        float u = lp + iTime * DB_DB_SIZE * 0.3 + intensity * DB_DB_SIZE * 0.2;

        float2 xy;
        xy.x = -position.z * sr + position.x * cr;
        xy.y = position.x * sr + position.z * cr;

        float x = abs(xy.x / xy.y);
        float angle = 0.02 * atan(x);

        const float f = 70.0;
        float noise = DB_DbValue(float2(angle, u * (1.0 / DB_DB_SIZE) * 0.05), f);
        noise = noise * 0.66 + 0.33 * DB_DbValue(float2(angle, u * (1.0 / DB_DB_SIZE) * 0.05), f * 2.0);

        float extraWidth = noise * 1.0 * (1.0 - saturate(i * (1.0 / DB_DB_STEPS) * 2.0 - 1.0));
        float alpha = saturate(noise * (intensity + extraWidth) * ((1.0 / DB_DB_SIZE) * 10.0 + 0.01) * dist * distMult);

        float3 col = 2.0 * lerp(float3(0.3, 0.2, 0.15) * insideCol, insideCol, min(1.0, intensity * 2.0));
        o = saturate(float4(col * alpha + o.rgb * (1.0 - alpha), o.a * (1.0 - alpha) + alpha));

        lp *= (1.0 / DB_DB_SIZE);
        o.rgb += redShift * (intensity * 1.0 + 0.5) * (1.0 / DB_DB_STEPS) * 100.0 * distMult / max(lp * lp, 1e-6);
    }

    o.rgb = saturate(o.rgb - 0.005);
    return o;
}

float3 DB_DbRotate(float3 v, float2 angle)
{
    float cy = cos(angle.y), sy = sin(angle.y);
    float2 yz = float2(cy * v.y - sy * v.z, cy * v.z + sy * v.y);
    v.y = yz.x; v.z = yz.y;
    float cx = cos(angle.x), sx = sin(angle.x);
    float2 xz = float2(cx * v.x - sx * v.z, cx * v.z + sx * v.x);
    v.x = xz.x; v.z = xz.y;
    return v;
}

// =============================================================================
// Starline entry point
// =============================================================================
float3 DB_EvaluateSky(float3 direction, float time)
{
    float speedMult  = DB_Param(0);   // Speed
    float brightness = DB_Param(1);   // Brightness

    float iTime = fmod(time * speedMult, 3600.0);

    // screen ray of the original: right = -y, up = z, forward = x (Starline Z up),
    // including the original's slight screen roll and offset
    float3 d = normalize(direction);
    float a = -d.y, b = d.z, fw = d.x;
    float ar = a * 0.985 + b * 0.174;
    float br = b * 0.985 - a * 0.174;
    float3 ray = normalize(float3(ar - 0.0186 * fw, br - 0.0238 * fw, fw));

    // camera exactly as in the original with the mouse at rest
    float3 pos = float3(0.0, 0.05, -5.0);
    float2 angle = float2(iTime * 0.1, 0.1 + 3.14);
    float dist = length(pos);
    pos = DB_DbRotate(pos, angle);
    angle -= min(0.3 / dist, 3.14) * float2(1.0, 0.5);
    ray = DB_DbRotate(ray, angle);

    float4 col = float4(0.0, 0.0, 0.0, 0.0);
    float4 glow = float4(0.0, 0.0, 0.0, 0.0);
    float4 outCol = float4(100.0, 100.0, 100.0, 100.0);

    [loop]
    for (int disks = 0; disks < 20; disks++)
    {
        [loop]
        for (int h = 0; h < 6; h++)
        {
            float dotpos = dot(pos, pos);
            float invDist = rsqrt(dotpos);
            float centDist = dotpos * invDist;
            float stepDist = 0.92 * abs(pos.y / ray.y);
            float farLimit = centDist * 0.5;
            float closeLimit = centDist * 0.1 + 0.05 * centDist * centDist * (1.0 / DB_DB_SIZE);
            stepDist = min(stepDist, min(farLimit, closeLimit));

            float invDistSqr = invDist * invDist;
            float bendForce = stepDist * invDistSqr * DB_DB_SIZE * 0.625;
            ray = normalize(ray - (bendForce * invDist) * pos);
            pos += stepDist * ray;

            glow += float4(1.2, 1.1, 1.0, 1.0) * (0.01 * stepDist * invDistSqr * invDistSqr * saturate(centDist * 2.0 - 1.2));
        }

        float dist2 = length(pos);

        if (dist2 < DB_DB_SIZE * 0.1)          // ray sucked in to BH
        {
            outCol = float4(col.rgb * col.a + glow.rgb * (1.0 - col.a), 1.0);
            break;
        }
        if (dist2 > DB_DB_SIZE * 1000.0)       // ray escaped BH
        {
            float3 bg = DB_DbBackground(ray);
            outCol = float4(col.rgb * col.a + bg * (1.0 - col.a) + glow.rgb * (1.0 - col.a), 1.0);
            break;
        }
        if (abs(pos.y) <= DB_DB_SIZE * 0.002)  // ray hit accretion disk
        {
            float4 diskCol = DB_DbRaymarchDisk(ray, pos, iTime);
            pos.y = 0.0;
            pos += abs(DB_DB_SIZE * 0.001 / ray.y) * ray;
            col = float4(diskCol.rgb * (1.0 - col.a) + col.rgb, col.a + diskCol.a * (1.0 - col.a));
        }
    }

    // if the ray never escaped or got sucked in
    if (outCol.r == 100.0)
        outCol = float4(col.rgb + glow.rgb * (col.a + glow.a), 1.0);

    float3 c = pow(max(outCol.rgb, 0.0), 0.6);
    // The original outputs display (sRGB) colors; Starline wants linear RGB
    return pow(saturate(c), 2.2) * brightness;
}
