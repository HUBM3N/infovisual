// =============================================================================
// [3] Purple Vortex  (from purple_vortex.hlsl)
// =============================================================================
// Purple Vortex: user-approved purple variant of Abstract Vortex.
// Fixed +65-degree axis; unchanged approved luminance palette (2026-09-05).
// Abstract Vortex -- Frostbyte_ ("Shader by Frostbyte"), 2026-01-06.
// Original: https://www.shadertoy.com/view/wcyBD3
// Licensed under CC BY-NC-SA 4.0:
// https://creativecommons.org/licenses/by-nc-sa/4.0/
// Adaptation (2026-09-05), same license: GLSL -> HLSL, initialized state,
// 360-degree Z-up sky projection, elevated tunnel axis, periodic animation.
// Personal/non-commercial use confirmed by the user. See purple_vortex.LICENSE.md.
//
// Original credits: influenced by Xor's Surf 2 (3fKSzc); Xor's Dot Noise
// (wfsyRX); ACES tonemap (Xc3yzM). Original fork: Abstract Slime (tcKczz).
// All referenced shader IDs are at https://www.shadertoy.com/view/<id>.

#ifndef PVX_PURPLE_LOOP
#define PVX_PURPLE_LOOP iLoop
#endif

// GLSL mat2 constructors are column-major. Preserve the original rotation.
float2 PVX_vortex_rotate( float2 v, float angle )
{
    float s = sin( angle ), c = cos( angle );
    return float2( c * v.x + s * v.y, -s * v.x + c * v.y );
}

float3 PVX_vortex_aces( float3 color )
{
    // Rows here store the GLSL columns; mul(vector, matrix) is intentional.
    const float3x3 m1 = float3x3(
        0.59719, 0.07600, 0.02840,
        0.35458, 0.90834, 0.13383,
        0.04823, 0.01566, 0.83777 );
    const float3x3 m2 = float3x3(
        1.60475, -0.10208, -0.00327,
        -0.53108, 1.10813, -0.07276,
        -0.07367, -0.00605, 1.07602 );
    float3 v = mul( color, m1 );
    float3 a = v * ( v + 0.0245786 ) - 0.000090537;
    float3 b = v * ( 0.983729 * v + 0.4329510 ) + 0.238081;
    return saturate( mul( a / b, m2 ) );
}

// Xor's Dot Noise: https://www.shadertoy.com/view/wfsyRX
float PVX_vortex_noise( float3 p )
{
    const float PHI = 1.618033988;
    const float3x3 GOLD = float3x3(
        -0.571464913, +0.814921382, +0.096597072,
        -0.278044873, -0.303026659, +0.911518454,
        +0.772087367, +0.494042493, +0.399753815 );
    return dot( cos( mul( p, GOLD ) ), sin( mul( GOLD, PHI * p ) ) );
}

float3 PVX_vortex_volume( float3 direction, float loop_phase )
{
    // Original endless translation cannot close (dot noise has irrational
    // frequencies). Keep the volume and march, but use a closed camera path
    // and whole rotations, rather than crossfading two different tunnels.
    float phase = TAU * frac( loop_phase );
    float3 p = float3( 0.0, 0.0, 16.0 + 0.65 * sin( phase ) );
    float3 light = float3( 0.0, 0.0, 0.0 );
    [unroll] for ( int i = 0; i < 10; ++i )
    {
        float3 b = p;
        b.xy = PVX_vortex_rotate( sin( b.xy ), 24.0 + phase + b.z * 3.0 );
        float step_size = 0.001 + abs( PVX_vortex_noise( b * 12.0 ) / 12.0
                                     - PVX_vortex_noise( b ) ) * 0.4;
        step_size = max( step_size, 2.0 - length( p.xy ) );
        step_size += abs( p.y * 0.75 + sin( p.z + 1.6 + phase + p.x * 1.5 ) ) * 0.2;
        p += direction * step_size;
        light += ( 1.0 + sin( float( i ) + length( p.xy * 0.1 )
                              + float3( 3.0, 1.5, 1.0 ) ) ) / step_size;
    }
    return PVX_vortex_aces( light * light / 600.0 );
}

void PVX_mainImage( out vec4 color, in vec2 fragCoord )
{
    float3 world_ray = skyDirFrag( fragCoord );
    // Tunnel points 65 degrees ABOVE the horizon, with world Z up. Rays are
    // sampled over the full sphere, never a flat ShaderToy screenshot.
    const float elevation = PI * ( 65.0 / 180.0 );
    const float c = cos( elevation ), s = sin( elevation );
    float3 direction = float3( world_ray.x,
                              c * world_ray.z - s * world_ray.y,
                              c * world_ray.y + s * world_ray.z );
    float3 display_color = PVX_vortex_volume( direction, PVX_PURPLE_LOOP );
    float l=dot(display_color,float3(.2126,.7152,.0722));
    float3 purple=lerp(float3(.007,.002,.022),float3(.29,.025,.57),smoothstep(.02,.52,l));
    purple=lerp(purple,float3(.83,.42,1.0),smoothstep(.42,.94,l));
    display_color=purple;
    // ShaderToy's displayed output is already display-referred. skyrender
    // encodes linear -> sRGB for PNG, so undo that here to avoid lifting
    // shadows twice and washing out the approved purple contrast.
    float3 linear_color;
    [unroll] for ( int channel = 0; channel < 3; ++channel )
        linear_color[channel] = display_color[channel] <= 0.04045
            ? display_color[channel] / 12.92
            : pow( ( display_color[channel] + 0.055 ) / 1.055, 2.4 );
    color = vec4( linear_color, 1.0 );
}

float3 PVX_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    PVX_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
