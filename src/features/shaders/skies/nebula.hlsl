// =============================================================================
// [7] Nebula  (from nebula.hlsl)
// =============================================================================
// Nebulosa — design de ceu para o skyrender.
//
// LOOP COSTURADO: a animacao nao usa iTime, usa iLoop (0..1 ao longo do set).
// O movimento vem de um deslocamento que percorre um CIRCULO — cos/sin de
// TAU*iLoop — entao no ultimo quadro o campo voltou exatamente ao estado do
// primeiro. Num flipbook isso e obrigatorio: com iTime linear o ceu daria um
// solavanco visivel toda vez que o ciclo reiniciasse.
//
// Disponivel: skyDir(uv), skyDirFrag(fragCoord), iLoop, iTime, iFrame,
//             iFrameCount, iResolution, TAU, PI

float NEB_hash13( float3 p )
{
    p = frac( p * 0.1031 );
    p += dot( p, p.yzx + 33.33 );
    return frac( ( p.x + p.y ) * p.z );
}

float NEB_noise3( float3 p )
{
    float3 i = floor( p );
    float3 f = frac( p );
    f = f * f * ( 3.0 - 2.0 * f );

    float n000 = NEB_hash13( i + float3( 0, 0, 0 ) );
    float n100 = NEB_hash13( i + float3( 1, 0, 0 ) );
    float n010 = NEB_hash13( i + float3( 0, 1, 0 ) );
    float n110 = NEB_hash13( i + float3( 1, 1, 0 ) );
    float n001 = NEB_hash13( i + float3( 0, 0, 1 ) );
    float n101 = NEB_hash13( i + float3( 1, 0, 1 ) );
    float n011 = NEB_hash13( i + float3( 0, 1, 1 ) );
    float n111 = NEB_hash13( i + float3( 1, 1, 1 ) );

    return lerp( lerp( lerp( n000, n100, f.x ), lerp( n010, n110, f.x ), f.y ),
                 lerp( lerp( n001, n101, f.x ), lerp( n011, n111, f.x ), f.y ), f.z );
}

// FBM com deslocamento circular por oitava. Cada oitava anda no seu proprio
// circulo, com raio e fase diferentes — da a sensacao de camadas se movendo
// uma sobre a outra sem que nenhuma quebre o loop.
float NEB_fbm( float3 p, float phase )
{
    float sum = 0.0;
    float amp = 0.5;
    float radius = 0.35;

    [unroll]
    for ( int o = 0; o < 5; ++o )
    {
        float a = phase + float( o ) * 1.7;
        float3 drift = float3( cos( a ), sin( a ), cos( a * 0.5 ) ) * radius;
        sum += amp * NEB_noise3( p + drift );
        p *= 2.02;
        amp *= 0.5;
        radius *= 0.75;
    }
    return sum;
}

void NEB_mainImage( out vec4 fragColor, in vec2 fragCoord )
{
    float3 dir = skyDirFrag( fragCoord );
    float phase = TAU * iLoop;

    // --- fundo: gradiente do horizonte ao zenite -----------------------------
    float up = saturate( dir.z * 0.5 + 0.5 );
    float3 horizon = float3( 0.055, 0.035, 0.095 );
    float3 zenith  = float3( 0.008, 0.010, 0.030 );
    float3 col = lerp( horizon, zenith, pow( up, 0.65 ) );

    // --- nebulosa ------------------------------------------------------------
    // Duas camadas em escalas diferentes: a grande define a forma, a fina da
    // o filamento. A segunda usa a primeira como dominio (domain warping), que
    // e o que faz a nuvem parecer esticada em vez de manchada.
    float base = NEB_fbm( dir * 2.1, phase );
    float warp = NEB_fbm( dir * 4.3 + base * 1.4, phase + 2.1 );

    // Limiar alto de proposito: sem ele o FBM (que tende a 0.5) cobre a esfera
    // inteira e o resultado vira uma mancha uniforme, sem ceu limpo entre os
    // bracos. O expoente puxa o contraste de volta depois do corte.
    float density = saturate( warp * 2.3 - 0.95 );
    density = pow( density, 1.6 );

    // Cor vem de um campo PROPRIO, em escala baixa e fase deslocada — nao do
    // mesmo 'base' da forma. Amarrar cor a densidade era o que fazia tudo cair
    // na mesma faixa de magenta.
    float tint = NEB_fbm( dir * 1.3 + 11.7, phase + 4.2 );
    // O FBM tem media ~0.48; cortar em 0.35 jogava quase tudo para o lado
    // quente e o azul nunca aparecia. Cortando ACIMA da media, as duas cores
    // dividem a esfera.
    tint = saturate( ( tint - 0.50 ) * 3.6 );

    float3 cool = float3( 0.12, 0.45, 0.98 );
    float3 warm = float3( 0.85, 0.13, 0.50 );
    float3 nebula = lerp( cool, warm, tint );

    // Nucleos quentes so nos picos de densidade.
    nebula += float3( 1.0, 0.62, 0.28 ) * pow( density, 4.0 ) * 0.45;

    // Ganho baixo de proposito. Com 1.6 o canal vermelho saturava em quase toda
    // area densa: tudo virava dourado clipado e o azul da rampa nunca aparecia.
    // O problema era EXPOSICAO, nao a escolha de cor.
    col += nebula * density * 0.95;

    // --- estrelas ------------------------------------------------------------
    // Grade quantizada na direcao: cada celula acende ou nao. O cintilar usa
    // harmonico INTEIRO de iLoop, senao quebraria a costura do ciclo.
    float3 cell = floor( dir * 260.0 );
    float star = NEB_hash13( cell );
    star = pow( saturate( star - 0.9825 ) * 57.0, 3.0 );

    float twinkle = 0.65 + 0.35 * sin( TAU * iLoop * 3.0 + NEB_hash13( cell + 7.3 ) * TAU );
    float3 star_tint = lerp( float3( 0.75, 0.85, 1.0 ), float3( 1.0, 0.85, 0.65 ),
                             NEB_hash13( cell + 19.1 ) );

    // Estrela atras da nebulosa densa fica encoberta.
    col += star * twinkle * star_tint * saturate( 1.0 - density * 1.6 );

    // --- acabamento ----------------------------------------------------------
    // Escurece perto do horizonte: sem isto a metade de baixo compete com o
    // mapa e o ceu perde profundidade.
    col *= smoothstep( -0.35, 0.15, dir.z ) * 0.85 + 0.15;

    fragColor = vec4( col, 1.0 );
}

float3 NEB_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    NEB_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
