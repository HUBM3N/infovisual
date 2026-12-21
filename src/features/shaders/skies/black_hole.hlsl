// =============================================================================
// [9] Black Hole  (from blackhole.hlsl)
// =============================================================================
// Buraco negro — disco de acrecao com lente gravitacional, para CEU.
//
// Implementacao propria da tecnica classica: integracao de geodesica de
// Schwarzschild pela aproximacao a = -1.5*h^2*r/|r|^5, disco de acrecao com
// gradiente de temperatura, feixe Doppler e anel de fotons.
//
// POR QUE ISTO FUNCIONA COMO SKYBOX: a lente gravitacional depende da posicao
// do observador. Um skybox e visto de um ponto fixo: a base geodesica e fixa,
// com turbulencia ARTISTICA periodica aplicada so ao fundo estelar. A sombra
// permanece ancorada no ceu do mapa quando o jogador vira a cabeca.
//
// CUSTO: e o shader mais caro daqui. Cada pixel integra a geodesica passo a
// passo. Em 2048x1024 conte alguns segundos POR QUADRO. Baixe BHO_STEPS para
// iterar o design e suba so no render final.
//
// ENQUADRAMENTO: a camera fisica continua acima do disco. Rotacionamos os
// raios do panorama para colocar o centro a 45 graus ACIMA do horizonte,
// preservando a inclinacao aparente do disco e a lente gravitacional.
// Qualidade final: panorama 4096x2048, 120 quadros.

#define BHO_STEPS      380
#define BHO_DT         0.0775
#define BHO_HORIZON    1.0     // raio de Schwarzschild em unidades do shader
#define BHO_DISK_IN    2.6
#define BHO_DISK_OUT   11.0
#define BHO_CAM_POS    float3( 0.0, -11.5, 1.9 )
#define BHO_ESCAPE     70.0

// Override apenas para testes offline de costura. Toda animacao e periodica.
#ifndef BHO_GARGANTUA_LOOP
#define BHO_GARGANTUA_LOOP iLoop
#endif

float3 BHO_rotate_axis( float3 v, float3 axis, float angle )
{
    float c = cos( angle ), s = sin( angle );
    return v * c + cross( axis, v ) * s + axis * dot( axis, v ) * ( 1.0 - c );
}

// Turbulencia artistica sobre o fundo ja lenteado; nao move a sombra/disco.
// Decai fora da vizinhanca do buraco negro e fecha com harmonicos inteiros.
float3 BHO_animated_lens( float3 bent, float3 view_ray )
{
    float phase = TAU * BHO_GARGANTUA_LOOP;
    float3 axis = normalize( -BHO_CAM_POS );
    float facing = dot( view_ray, axis );
    float radius = length( cross( view_ray, axis ) );
    float influence = ( 1.0 - smoothstep( 0.20, 0.85, radius ) )
                    * smoothstep( 0.0, 0.5, facing );
    float swirl = influence * ( 0.045 * sin( phase - radius * 9.0 )
                              + 0.018 * sin( 2.0 * phase + radius * 15.0 ) );
    bent = BHO_rotate_axis( bent, axis, swirl );
    // Onda radial suave: estrelas comprimem/expandem entre os arcos.
    float ripple = influence * 0.010 * sin( phase * 2.0 - radius * 22.0 );
    float3 radial_axis = cross( view_ray, axis );
    radial_axis /= max( length( radial_axis ), 0.0001 );
    return normalize( BHO_rotate_axis( bent, radial_axis, ripple ) );
}

float BHO_hash13( float3 p )
{
    p = frac( p * 0.1031 );
    p += dot( p, p.yzx + 33.33 );
    return frac( ( p.x + p.y ) * p.z );
}

float BHO_noise3( float3 p )
{
    float3 i = floor( p );
    float3 f = frac( p );
    f = f * f * ( 3.0 - 2.0 * f );
    float n000 = BHO_hash13( i + float3( 0, 0, 0 ) ), n100 = BHO_hash13( i + float3( 1, 0, 0 ) );
    float n010 = BHO_hash13( i + float3( 0, 1, 0 ) ), n110 = BHO_hash13( i + float3( 1, 1, 0 ) );
    float n001 = BHO_hash13( i + float3( 0, 0, 1 ) ), n101 = BHO_hash13( i + float3( 1, 0, 1 ) );
    float n011 = BHO_hash13( i + float3( 0, 1, 1 ) ), n111 = BHO_hash13( i + float3( 1, 1, 1 ) );
    return lerp( lerp( lerp( n000, n100, f.x ), lerp( n010, n110, f.x ), f.y ),
                 lerp( lerp( n001, n101, f.x ), lerp( n011, n111, f.x ), f.y ), f.z );
}

float BHO_fbm3( float3 p )
{
    float s = 0.0, a = 0.5;
    [unroll] for ( int o = 0; o < 4; ++o ) { s += a * BHO_noise3( p ); p *= 2.03; a *= 0.5; }
    return s;
}

float3 BHO_aces( float3 x )
{
    const float a = 2.51, b = 0.03, c = 2.43, d = 0.59, e = 0.14;
    return saturate( ( x * ( a * x + b ) ) / ( x * ( c * x + d ) + e ) );
}

// Fundo estelar. E ele que revela a lente: as estrelas atras do buraco negro
// aparecem arrastadas em anel, e isso so acontece porque amostramos com a
// direcao JA DESVIADA no fim da integracao.
float3 BHO_stars( float3 dir )
{
    float3 cell = floor( dir * 340.0 );
    float s = BHO_hash13( cell );
    s = pow( saturate( s - 0.9885 ) * 88.0, 3.0 );
    float3 tint = lerp( float3( 0.72, 0.82, 1.0 ), float3( 1.0, 0.88, 0.70 ),
                        BHO_hash13( cell + 21.7 ) );

    // Cada estrela conserva sua identidade e pulsa em uma fase propria.
    float phase = TAU * BHO_GARGANTUA_LOOP;
    float seed = TAU * BHO_hash13( cell + 47.3 );
    float twinkle = 0.88 + 0.16 * sin( phase + seed )
                         + 0.06 * sin( 2.0 * phase - seed );

    // Poeira galactica fraca, so para o fundo nao ser preto puro.
    float dust = BHO_fbm3( dir * 3.1 ) * 0.5;
    float3 haze = float3( 0.020, 0.022, 0.040 ) * saturate( dust * 1.6 - 0.35 );

    return s * tint * 1.6 * twinkle + haze;
}

// Emissao do disco no ponto de cruzamento.
float3 BHO_disk_sample( float3 hit, float3 ray_dir )
{
    float r = length( hit.xy );
    float ang = atan2( hit.y, hit.x );

    // Normalizado 0..1 do raio interno ao externo.
    float u = saturate( ( r - BHO_DISK_IN ) / ( BHO_DISK_OUT - BHO_DISK_IN ) );

    // Mistura duas rotacoes de voltas INTEIRAS: cisalhamento continuo no
    // raio sem perder a costura nem criar saltos nas bordas dos aneis.
    float phase = TAU * BHO_GARGANTUA_LOOP;
    float rate = max( 1.0, 7.0 / pow( max( r, 0.001 ) * 0.35, 1.5 ) );
    float turns = floor( rate );
    float spin = ang + phase * turns;
    float spin_next = ang + phase * ( turns + 1.0 );

    // Filamentos: ruido em coordenadas polares esticado no angulo.
    float3 q = float3( cos( spin ) * r, sin( spin ) * r, 0.0 );
    float3 q_next = float3( cos( spin_next ) * r, sin( spin_next ) * r, 0.0 );
    float fil = BHO_fbm3( q * 1.15 + float3( 0.0, 0.0, r * 2.0 ) );
    float fil_next = BHO_fbm3( q_next * 1.15 + float3( 0.0, 0.0, r * 2.0 ) );
    fil = lerp( fil, fil_next, smoothstep( 0.0, 1.0, frac( rate ) ) );
    fil = saturate( fil * 1.7 - 0.35 );

    // Frentes espirais de plasma e ondas viajantes, legiveis no flipbook.
    float spiral = pow( 0.5 + 0.5 * sin( 3.0 * ang - r * 1.65 - 2.0 * phase
                                       + 0.55 * sin( ang + r - phase ) ), 3.0 );
    float flow = 0.83 + 0.42 * spiral
                     + 0.09 * sin( r * 5.0 + 2.0 * ang - 3.0 * phase );

    // Gradiente de temperatura: interno quente/azulado, externo frio/alaranjado.
    float3 hot  = float3( 1.00, 0.94, 0.82 );
    float3 mid  = float3( 1.00, 0.62, 0.25 );
    float3 cold = float3( 0.62, 0.20, 0.06 );
    float3 tint = u < 0.45 ? lerp( hot, mid, u / 0.45 )
                           : lerp( mid, cold, ( u - 0.45 ) / 0.55 );

    // Brilho cai com o raio (aproximacao do perfil de temperatura).
    float bright = pow( 1.0 - u, 2.2 ) * 1.7 + 0.08;

    // Feixe Doppler: o lado do disco que vem na direcao do observador fica
    // muito mais brilhante. E o detalhe que faz a imagem parecer Gargantua e
    // nao um anel simetrico de plastico.
    float3 orbit = normalize( float3( -hit.y, hit.x, 0.0 ) );
    float beam = dot( orbit, -ray_dir );
    float doppler = pow( saturate( 0.5 + 0.5 * beam ), 3.0 ) * 3.2 + 0.18;

    // Borda interna: anel de fotons, fino e muito quente.
    float photon = smoothstep( BHO_DISK_IN + 0.55, BHO_DISK_IN, r ) * 2.0;

    float shimmer = 0.94 + 0.06 * sin( 4.0 * ang - 2.0 * phase );
    return tint * bright * doppler * ( 0.28 + fil * 1.2 ) * flow
         + hot * photon * shimmer;
}

void BHO_mainImage( out vec4 fragColor, in vec2 fragCoord )
{
    float3 rd = skyDirFrag( fragCoord );

    // Sem esta rotacao, -BHO_CAM_POS aponta 9.38 graus abaixo do horizonte.
    // Inversa de Rx(elevation + camera_pitch): o centro passa para +45 graus
    // no panorama Z-up. A rotacao nao depende de iLoop, evitando deriva.
    const float elevation = PI * 0.25;
    const float camera_pitch = atan2( BHO_CAM_POS.z, length( BHO_CAM_POS.xy ) );
    const float angle = elevation + camera_pitch;
    const float c = cos( angle ), s = sin( angle );
    rd = float3( rd.x, c * rd.y + s * rd.z, -s * rd.y + c * rd.z );

    float3 pos = BHO_CAM_POS;
    float3 dir = rd;

    // Momento angular do foton: constante da geodesica, calculado uma vez.
    float3 hvec = cross( pos, dir );
    float h2 = dot( hvec, hvec );

    float3 col = float3( 0.0, 0.0, 0.0 );
    float trans = 1.0;   // quanto do fundo ainda passa
    bool captured = false;

    [loop]
    for ( int i = 0; i < BHO_STEPS; ++i )
    {
        float3 prev = pos;

        // Aproximacao de Schwarzschild: a curvatura puxa o raio para o centro
        // com peso h^2/r^5. Newton sozinho nao produz o anel de fotons.
        float r2 = dot( pos, pos );
        float3 acc = -1.5 * h2 * pos / ( r2 * r2 * sqrt( r2 ) );

        dir += acc * BHO_DT;
        pos += dir * BHO_DT;

        float r = length( pos );

        if ( r < BHO_HORIZON )
        {
            captured = true;
            break;
        }

        // Cruzou o plano do disco entre o passo anterior e este.
        if ( prev.z * pos.z < 0.0 )
        {
            float k = prev.z / ( prev.z - pos.z );
            float3 hit = lerp( prev, pos, k );
            float rr = length( hit.xy );

            if ( rr > BHO_DISK_IN && rr < BHO_DISK_OUT )
            {
                // Opacidade cresce para dentro: o disco e mais denso perto.
                float u = saturate( ( rr - BHO_DISK_IN ) / ( BHO_DISK_OUT - BHO_DISK_IN ) );
                float opacity = ( 1.0 - u ) * 0.85 + 0.10;

                col += BHO_disk_sample( hit, normalize( dir ) ) * trans * opacity;
                trans *= ( 1.0 - opacity );
            }
        }

        if ( r > BHO_ESCAPE )
        {
            break;
        }
    }

    // O fundo entra com a direcao DESVIADA — e daqui que vem o arrasto das
    // estrelas em torno da sombra.
    if ( !captured )
    {
        col += BHO_stars( BHO_animated_lens( normalize( dir ), rd ) ) * trans;
    }

    // Halo tenue em volta da sombra, no lugar do bloom multi-pass do original.
    // Aqui nao ha segundo passe: o skyrender e single-pass, entao o brilho tem
    // de ser emitido, nao borrado depois.
    float3 to_hole = normalize( -BHO_CAM_POS );
    float rim = pow( saturate( dot( rd, to_hole ) ), 90.0 );
    if ( !captured )
        col += float3( 0.85, 0.72, 0.52 ) * rim * 0.25;

    fragColor = vec4( BHO_aces( col * 0.95 ), 1.0 );
}

float3 BHO_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    BHO_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
