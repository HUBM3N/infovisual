// =============================================================================
// [10] Cyberwave  (from cyberwave.hlsl)
// =============================================================================
// Cyberwave — céu procedural original para o skyrender.
//
// Estética: cidade distante em silhueta, névoa azul/roxa e malha neon no
// hemisfério inferior. A animação usa apenas iLoop, então o quadro final
// coincide com o inicial quando o animated skybox volta ao começo.

float CYB_hash11( float p )
{
    return frac( sin( p * 127.1 + 311.7 ) * 43758.5453123 );
}

float CYB_hash13( float3 p )
{
    p = frac( p * 0.1031 );
    p += dot( p, p.yzx + 33.33 );
    return frac( ( p.x + p.y ) * p.z );
}

float CYB_value_noise( float3 p )
{
    float3 i = floor( p );
    float3 f = frac( p );
    f = f * f * ( 3.0 - 2.0 * f );

    float n000 = CYB_hash13( i );
    float n100 = CYB_hash13( i + float3( 1, 0, 0 ) );
    float n010 = CYB_hash13( i + float3( 0, 1, 0 ) );
    float n110 = CYB_hash13( i + float3( 1, 1, 0 ) );
    float n001 = CYB_hash13( i + float3( 0, 0, 1 ) );
    float n101 = CYB_hash13( i + float3( 1, 0, 1 ) );
    float n011 = CYB_hash13( i + float3( 0, 1, 1 ) );
    float n111 = CYB_hash13( i + float3( 1, 1, 1 ) );

    return lerp( lerp( lerp( n000, n100, f.x ), lerp( n010, n110, f.x ), f.y ),
                 lerp( lerp( n001, n101, f.x ), lerp( n011, n111, f.x ), f.y ), f.z );
}

float CYB_fog_field( float3 p, float phase )
{
    float value = 0.0;
    float amplitude = 0.55;

    [unroll]
    for ( int octave = 0; octave < 4; ++octave )
    {
        const float angle = phase * ( 0.22 + octave * 0.07 ) + octave * 1.73;
        const float3 drift = float3( cos( angle ), sin( angle ), cos( angle * 0.7 ) )
            * ( 0.28 / ( octave + 1.0 ) );
        value += amplitude * CYB_value_noise( p + drift );
        p = p * 2.03 + float3( 4.7, 1.9, 8.1 );
        amplitude *= 0.5;
    }

    return value;
}

float CYB_neon_grid( float coordinate, float width )
{
    const float edge = min( frac( coordinate ), 1.0 - frac( coordinate ) );
    return 1.0 - smoothstep( width, width * 2.0, edge );
}

void CYB_mainImage( out vec4 fragColor, in vec2 fragCoord )
{
    const float3 dir = skyDirFrag( fragCoord );
    const float phase = TAU * iLoop;

    // --- atmosfera ---------------------------------------------------------
    const float horizon = exp( -abs( dir.z ) * 7.0 );
    const float upper = saturate( dir.z * 0.65 + 0.28 );
    float3 color = lerp( float3( 0.006, 0.004, 0.025 ),
                         float3( 0.022, 0.010, 0.070 ), upper );
    color += float3( 0.11, 0.035, 0.28 ) * horizon * 0.48;
    color += float3( 0.03, 0.16, 0.50 ) * horizon * 0.25;

    // Névoa com deslocamento circular: o ciclo fecha sem salto visível.
    const float3 fog_pos = dir * 3.4 + float3( cos( phase ) * 0.55,
                                                sin( phase ) * 0.45,
                                                cos( phase * 2.0 ) * 0.18 );
    const float fog = saturate( ( CYB_fog_field( fog_pos, phase ) - 0.43 ) * 2.4 );
    const float fog_mask = fog * horizon * smoothstep( -0.16, 0.30, dir.z );
    const float tint_wave = 0.5 + 0.5 * sin( phase + dir.x * 4.0 + dir.y * 3.0 );
    color += lerp( float3( 0.10, 0.28, 0.95 ), float3( 0.85, 0.08, 0.74 ), tint_wave )
        * fog_mask * 0.52;

    // --- skyline procedural ------------------------------------------------
    const float azimuth = atan2( dir.y, dir.x ) / TAU + 0.5;
    const float block = floor( azimuth * 190.0 );
    const float local_x = frac( azimuth * 190.0 );
    const float height = 0.018 + CYB_hash11( block ) * 0.095
        + step( 0.91, CYB_hash11( block + 17.0 ) ) * 0.12;
    const float roof = 1.0 - smoothstep( height - 0.010, height + 0.010, dir.z );
    const float building_band = smoothstep( -0.16, -0.04, dir.z )
        * ( 1.0 - smoothstep( height - 0.010, height + 0.012, dir.z ) );
    const float windows = step( 0.72, CYB_hash11( floor( local_x * 8.0 ) + block * 13.0
                                                + floor( ( dir.z + 0.16 ) * 130.0 ) ) );
    color = lerp( color, float3( 0.004, 0.004, 0.014 ), saturate( building_band + roof * 0.35 ) );
    color += float3( 0.10, 0.32, 0.90 ) * windows * building_band * 0.24;

    // --- plano da grade ----------------------------------------------------
    if ( dir.z < -0.012 )
    {
        // Interseção do raio com um plano abaixo do observador. Perto do
        // horizonte, depth cresce e as linhas convergem naturalmente.
        const float2 ground = dir.xy / max( -dir.z, 0.012 );
        const float depth = length( ground );
        const float line_width = 0.008 + depth * 0.00055;
        const float major = max( CYB_neon_grid( ground.x * 0.43, line_width ),
                                 CYB_neon_grid( ground.y * 0.43, line_width ) );
        const float minor = max( CYB_neon_grid( ground.x * 2.15, line_width * 0.36 ),
                                 CYB_neon_grid( ground.y * 2.15, line_width * 0.36 ) );
        const float fade = exp( -depth * 0.043 ) * smoothstep( -0.02, -0.20, dir.z );
        const float pulse = 0.78 + 0.22 * sin( phase * 2.0 - depth * 0.20 );

        color = lerp( color, float3( 0.004, 0.002, 0.020 ), fade * 0.82 );
        color += float3( 0.72, 0.04, 0.95 ) * major * fade * pulse * 1.25;
        color += float3( 0.03, 0.30, 1.00 ) * minor * fade * pulse * 0.34;
    }

    // Pontos luminosos altos ajudam a escala sem competir com a cidade.
    const float3 star_cell = floor( dir * 190.0 );
    const float star = pow( saturate( CYB_hash13( star_cell ) - 0.991 ) * 112.0, 3.0 );
    const float twinkle = 0.75 + 0.25 * sin( phase * 3.0 + CYB_hash13( star_cell + 3.1 ) * TAU );
    color += star * twinkle * float3( 0.45, 0.62, 1.0 ) * smoothstep( 0.04, 0.38, dir.z );

    fragColor = vec4( max( color, 0.0 ), 1.0 );
}

float3 CYB_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    CYB_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
