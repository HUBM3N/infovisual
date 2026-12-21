// =============================================================================
// [1] Aurora Borealis  (from boreal.hlsl)
// =============================================================================
// Boreal Starry Night -- adaptacao de "Boreal Starry Night" por BrutPitt
// (Michele Morrone), 2019-03-08. Original: https://www.shadertoy.com/view/3slXDB
// Fonte standalone: https://github.com/BrutPitt/BorealStarryNight
//
// Copyright (c) 2018-2024 Michele Morrone
// All rights reserved.
// https://michelemorrone.eu - https://brutpitt.com
//
// Distribuido sob os termos da licenca BSD 2-Clause. O aviso de copyright
// acima, a lista de condicoes e o disclaimer estao preservados em
// boreal.LICENSE.md, que acompanha este arquivo e os assets gerados.
//
// Ao contrario dos outros ceus do projeto, esta licenca é PERMISSIVA: nao tem
// clausula NC. Ver boreal.LICENSE.md.
//
// Mudancas (2026-09-09): GLSL -> HLSL; cena de tela virou ceu 360 Z-up; chao
// removido; aurora reancorada em coordenadas cilindricas periodicas em azimute;
// lua, cometa e campo de estrelas reconstruidos em espaco ANGULAR; animacao
// fechada em loop. Detalhes no LICENSE.md.

#ifndef BOR_BOREAL_LOOP
#define BOR_BOREAL_LOOP iLoop
#endif

// Ligas/desliga os elementos. O original mostra tudo (menos FRACTAL_SKY, que
// ja vem desligado la e nao foi portado -- ele usa fract(sin(iTime)) por
// quadro, que e ruido branco temporal e nao fecha loop de jeito nenhum).
#ifndef BOR_BOREAL_MOON
#define BOR_BOREAL_MOON 1
#endif
#ifndef BOR_BOREAL_COMET
#define BOR_BOREAL_COMET 1
#endif
#ifndef BOR_BOREAL_GLOW
#define BOR_BOREAL_GLOW 1
#endif

// Aurora: quantas celulas de ruido dao a volta no ceu, e quantas voltas
// INTEIRAS cada uma das 4 camadas faz por ciclo. O original anima empurrando
// o tempo no eixo z do ruido, o que nao fecha (o valor de ruido nao e
// periodico em z). Aqui cada camada gira um numero inteiro de voltas: cada
// uma sozinha e exatamente periodica, e como as taxas diferem a soma
// MORFA em vez de so deslizar. Mesma ideia das "whole rotations" do
// gargantua2, sem crossfade.
#ifndef BOR_BOREAL_WRAP
#define BOR_BOREAL_WRAP 1.05
#endif

// Centro da faixa da aurora, em fracao de 0 (horizonte) a 1 (zenite). Nao vem
// do original: la a vinheta era radial na TELA, e aqui a cortina precisa de um
// centro em elevacao. 0.52 = ~47 graus.
#ifndef BOR_BOREAL_BAND
#define BOR_BOREAL_BAND 0.52
#endif
#ifndef BOR_BOREAL_DRIFT_A
#define BOR_BOREAL_DRIFT_A 1.0
#endif
#ifndef BOR_BOREAL_DRIFT_B
#define BOR_BOREAL_DRIFT_B -2.0
#endif
#ifndef BOR_BOREAL_DRIFT_C
#define BOR_BOREAL_DRIFT_C 3.0
#endif
#ifndef BOR_BOREAL_DRIFT_D
#define BOR_BOREAL_DRIFT_D -1.0
#endif

// Lua: posicao e raio em GRAUS de ceu. A lua real tem 0.5 grau; a do original
// e estilizada e grande, entao o default aqui tambem e.
#ifndef BOR_BOREAL_MOON_AZIM
#define BOR_BOREAL_MOON_AZIM 31.0
#endif
#ifndef BOR_BOREAL_MOON_ELEV
#define BOR_BOREAL_MOON_ELEV 24.0
#endif
#ifndef BOR_BOREAL_MOON_RADIUS
#define BOR_BOREAL_MOON_RADIUS 3.8
#endif

// Cometa: passagens INTEIRAS por ciclo, e que fracao da passagem ele fica
// visivel. Inteiro = costura fechada.
#ifndef BOR_BOREAL_COMET_PASSES
#define BOR_BOREAL_COMET_PASSES 1.0
#endif
#ifndef BOR_BOREAL_COMET_DUTY
#define BOR_BOREAL_COMET_DUTY 0.42
#endif
// Larguras angulares em GRAUS. O original media em unidades de tela; aqui
// precisa ser angular e nao pode cair abaixo de ~2 texels, senao o rastro
// alia e vira pontilhado ao virar cubemap.
#ifndef BOR_BOREAL_COMET_BULB
#define BOR_BOREAL_COMET_BULB 0.7
#endif
#ifndef BOR_BOREAL_COMET_WIDTH
#define BOR_BOREAL_COMET_WIDTH 1.0
#endif

// Abaixo de que elevacao (graus) tudo apaga. O original multiplicava a cena
// por uma silhueta de terreno; num skybox isso seria chao pintado no ceu, com
// a geometria do mapa passando na frente. Trocado por apagamento no horizonte.
#ifndef BOR_BOREAL_HORIZON
#define BOR_BOREAL_HORIZON 16.0
#endif

// ---------------------------------------------------------------- utilidades
// (do original, sem mudanca)
float BOR_b_contrast( float v, float k ) { return clamp( k * ( v - 0.5 ) + 0.5, 0.0, 1.0 ); }
float3 BOR_b_gamma( float3 v, float g )   { return pow( max( v, 0.0 ), 1.0 / g ); }
float BOR_b_intensity( float3 c )         { return dot( c, float3( 0.299, 0.587, 0.114 ) ); }

float BOR_b_hash( float n ) { return frac( sin( n ) * 758.5453 ); }

// Ruido de valor em lattice inteiro, identico ao do original.
float BOR_b_noise( float3 x )
{
    float3 p = floor( x );
    float3 f = frac( x );
    float n = p.x + p.y * 57.0 + p.z * 800.0;
    return lerp( lerp( lerp( BOR_b_hash( n +   0.0 ), BOR_b_hash( n +   1.0 ), f.x ),
                       lerp( BOR_b_hash( n +  57.0 ), BOR_b_hash( n +  58.0 ), f.x ), f.y ),
                 lerp( lerp( BOR_b_hash( n + 800.0 ), BOR_b_hash( n + 801.0 ), f.x ),
                       lerp( BOR_b_hash( n + 857.0 ), BOR_b_hash( n + 858.0 ), f.x ), f.y ), f.z );
}

// 5 oitavas, com as escalas 2.02/2.03/2.01/2.04 do original -- os valores
// ligeiramente fora de 2.0 sao de proposito, evitam alinhamento de lattice.
float BOR_b_fbm( float3 p )
{
    float f  = 0.50000 * BOR_b_noise( p ); p *= 2.02;
          f += 0.25000 * BOR_b_noise( p ); p *= 2.03;
          f += 0.12500 * BOR_b_noise( p ); p *= 2.01;
          f += 0.06250 * BOR_b_noise( p ); p *= 2.04;
          f += 0.03125 * BOR_b_noise( p );
    return f * 1.032258;
}

// ------------------------------------------------------------------- aurora
float BOR_b_cloud( float3 p )
{
    p += BOR_b_fbm( float3( p.x, p.y, 0.0 ) * 0.5 ) * 2.25;
    float a = smoothstep( 0.0, 0.9, BOR_b_fbm( p * 2.0 ) * 2.2 - 1.1 );
    return a < 0.0 ? 0.0 : a;
}

// Coordenada da cortina. p.xy anda num CIRCULO, entao o campo e periodico em
// azimute por construcao -- sem isto a emenda de longitude do equiretangular
// corta a aurora ao meio. O raio cresce perto do horizonte, que e o que
// reproduz o leque do original (la vinha de dividir x pela altura de tela).
float3 BOR_b_curtain( float azimuth, float recession, float2 scale, float turns, float loop_phase )
{
    float a = azimuth + TAU * turns * frac( loop_phase );
#if BOREAL_SWAY
    // Gentle periodic sway for the Aurora Borealis preset, rather than full rotations.
    a = azimuth + 0.12 * sin(TAU * loop_phase + turns)
                + 0.04 * sin(2.0 * TAU * loop_phase - turns);
#endif
    float radius = recession * BOR_BOREAL_WRAP * scale.x;
    return float3( cos( a ) * radius, sin( a ) * radius, recession * scale.y );
}

// Vinheta do original (0.75 - dist*0.75), reancorada na elevacao: a cortina
// e mais forte na faixa media do ceu e cede no zenite.
float3 BOR_b_smooth_cloud( float3 c, float height )
{
    c *= 0.75 - saturate( abs( height - BOR_BOREAL_BAND ) * 1.35 ) * 0.75;
    float w = length( c );
    c = lerp( c * float3( 1.0, 1.2, 1.6 ), float3( w, w, w ) * float3( 1.0, 1.2, 1.0 ), w * 1.25 - 0.25 );
    return clamp( c, 0.0, 1.0 );
}

// SMOOTH_V do original: apaga quadraticamente abaixo do limiar. Os limiares
// .5/.35/.27 valem sem reescala, porque `height` aqui ocupa 0..1 do horizonte
// ao zenite igual ao position.y de tela do original.
float3 BOR_b_smooth_v( float3 c, float height, float threshold )
{
    if ( height < threshold )
    {
        float a = height / threshold;
        c *= a * a;
    }
    return c;
}

// --------------------------------------------------------------- star nest
// Volume "Star Nest" do original (speed 0, entao e estatico e fecha loop
// trivialmente). O raio de tela virou o raio do mundo: como e marcha
// volumetrica com dobra, funciona em 360 graus nativamente.
float3 BOR_b_starnest( float3 ray )
{
    const int   iterations = 16;
    const float formuparam = 0.53;
    const int   volsteps   = 4;
    const float stepsize   = 0.00733;
    const float tile       = 0.850;
    const float brightness = 0.0007;
    const float distfading = 1.75;

    float3 dir = ray;
    // As duas rotacoes do original, preservadas: orientam a estrutura da
    // dobra em relacao a direcao de vista.
    dir.xz = float2( dir.x * 0.803 + dir.z * 0.565, dir.x * 0.565 + dir.z * 0.803 );
    dir.xy = float2( dir.x * 0.9935 + dir.y * 0.0998, dir.x * 0.0998 + dir.y * 0.9935 );

    float3 from = float3( -0.4299, -0.7817, -0.3568 );

    float s = 0.0902, fade = 0.7, v = 0.0;
    [loop] for ( int r = 0; r < volsteps; ++r )
    {
        float3 p = from + s * dir * -9.9;
        p = abs( float3( tile, tile, tile ) - fmod( p, float3( tile * 2.0, tile * 2.0, tile * 2.0 ) ) );
        float pa = 0.0, a = 0.0;
        [loop] for ( int i = 0; i < iterations; ++i )
        {
            p = abs( p ) / dot( p, p ) - formuparam;
            a += abs( length( p ) - pa );
            pa = length( p );
        }
        a *= a * a;
        v += fade;
        v += s * a * brightness * fade;
        fade *= distfading;
        s += stepsize;
    }
    v = BOR_b_contrast( v * 0.009, 0.95 ) - 0.05;
    return BOR_b_gamma( float3( 0.43, 0.57, 0.97 ) * 1.7 * v, 0.7 );
}

// ------------------------------------------------------------- campo de estrelas
// O original usa nrand3(uv * iResolution.x): hash POR PIXEL, dependente da
// resolucao. Num panorama que vira cubemap isso viraria chuvisco e aliasing,
// e mudaria de aparencia a cada largura de render. Trocado por celulas
// ancoradas na face do cubo, como o gargantua2 -- estrela e um ponto no ceu,
// nao um pixel na textura.
float BOR_b_hash31( float3 p )
{
    p = frac( p * 0.1031 ); p += dot( p, p.yzx + 33.33 );
    return frac( ( p.x + p.y ) * p.z );
}

float3 BOR_b_starfield( float3 dir, float pixel_angle )
{
    float3 ad = abs( dir );
    float2 uv; float face;
    if ( ad.x > ad.y && ad.x > ad.z ) { uv = dir.yz / ad.x; face = dir.x > 0.0 ? 0.0 : 1.0; }
    else if ( ad.y > ad.z )           { uv = dir.xz / ad.y; face = dir.y > 0.0 ? 2.0 : 3.0; }
    else                              { uv = dir.xy / ad.z; face = dir.z > 0.0 ? 4.0 : 5.0; }

    float3 col = float3( 0.0, 0.0, 0.0 );
    [loop] for ( int layer = 0; layer < 2; ++layer )
    {
        float grid = layer == 0 ? 110.0 : 240.0;
        float2 g = uv * grid, cell = floor( g ), f = frac( g );
        [loop] for ( int y = -1; y <= 1; ++y )
        [loop] for ( int x = -1; x <= 1; ++x )
        {
            float2 cc = cell + float2( x, y );
            float h = BOR_b_hash31( float3( cc, face + float( layer ) * 7.0 ) );
            if ( h > 0.9915 )
            {
                float2 off = float2( BOR_b_hash31( float3( cc, face + 19.7 ) ),
                                     BOR_b_hash31( float3( cc, face + 41.1 ) ) );
                float2 q = float2( x, y ) + off - f;
                // Largura minima amarrada ao tamanho do pixel: a estrela nunca
                // fica menor que um texel, que e o que causaria cintilacao
                // aleatoria ao virar cubemap.
                float width = max( 0.11, pixel_angle * grid * 0.55 );
                float spark = exp( -dot( q, q ) / ( width * width ) );
                float power = 0.9 * ( 0.05 + 0.75 * pow( ( h - 0.9915 ) / 0.0085, 5.0 ) );
                col += float3( 0.67, 0.83, 0.97 ) * spark * power;
            }
        }
    }
    return col;
}

// ------------------------------------------------------------------- cometa
// Distancia angular de `ray` ao arco de grande circulo A->B. O original media
// distancia a um segmento em espaco de tela; em ceu tem de ser geodesica,
// senao o rastro se deforma perto dos polos do equiretangular.
float BOR_b_arc_dist( float3 ray, float3 A, float3 B )
{
    float3 n = cross( A, B );
    float nl = length( n );
    if ( nl < 1e-6 ) return acos( clamp( dot( ray, A ), -1.0, 1.0 ) );
    n /= nl;

    float off = asin( clamp( dot( ray, n ), -1.0, 1.0 ) );
    float3 proj = normalize( ray - n * dot( ray, n ) );

    float total = acos( clamp( dot( A, B ), -1.0, 1.0 ) );
    float tA = acos( clamp( dot( proj, A ), -1.0, 1.0 ) );
    float tB = acos( clamp( dot( proj, B ), -1.0, 1.0 ) );

    float along = ( tA + tB > total + 1e-4 ) ? min( tA, tB ) : 0.0;
    return sqrt( off * off + along * along );
}

float3 BOR_b_dir( float azimuth_deg, float elevation_deg )
{
    float a = PI * azimuth_deg / 180.0, e = PI * elevation_deg / 180.0;
    return float3( cos( e ) * cos( a ), cos( e ) * sin( a ), sin( e ) );
}

float3 BOR_b_comet( float3 ray, float loop_phase )
{
    float s = frac( loop_phase * BOR_BOREAL_COMET_PASSES );
    if ( s > BOR_BOREAL_COMET_DUTY ) return float3( 0.0, 0.0, 0.0 );
    float t = s / BOR_BOREAL_COMET_DUTY;

    // Entra alto e cai, atravessando o azimute. Aparece e desaparece com
    // brilho suave nas duas pontas, senao a passagem "liga" de repente.
    float3 A = BOR_b_dir( -60.0, 62.0 );
    float3 B = BOR_b_dir(  70.0,  6.0 );
    float3 head = normalize( lerp( A, B, t ) );
    float3 tail = normalize( lerp( A, B, max( t - 0.085, 0.0 ) ) );

    float bright = smoothstep( 0.0, 0.16, t ) * ( 1.0 - smoothstep( 0.72, 1.0, t ) );
    if ( bright <= 0.0 ) return float3( 0.0, 0.0, 0.0 );

    float bulb_sigma = PI * BOR_BOREAL_COMET_BULB / 180.0;
    float trail_w    = PI * BOR_BOREAL_COMET_WIDTH / 180.0;

    float head_d = acos( clamp( dot( ray, head ), -1.0, 1.0 ) );
    float bulb = exp( -( head_d * head_d ) / ( bulb_sigma * bulb_sigma ) );

    float trail = BOR_b_arc_dist( ray, head, tail );
    float streak = smoothstep( trail_w, 0.0, trail );
    float inner  = smoothstep( trail_w * 0.4, 0.0, trail );

    float3 col = float3( 1.0, 0.92, 0.80 ) * bulb * 1.8
               + float3( 1.0, 0.70, 0.20 ) * streak * 0.42
               + float3( 1.0, 0.45, 0.08 ) * inner  * 0.46;
    return col * bright;
}

// --------------------------------------------------------------------- lua
void BOR_b_moon( float3 ray, out float3 disc, out float3 halo )
{
    float3 center = BOR_b_dir( BOR_BOREAL_MOON_AZIM, BOR_BOREAL_MOON_ELEV );
    float ang = acos( clamp( dot( ray, center ), -1.0, 1.0 ) );
    float radius = PI * BOR_BOREAL_MOON_RADIUS / 180.0;

    // Crescente: disco menos um disco deslocado, como no original. O
    // deslocamento e FRACAO do raio, senao mudar BOR_BOREAL_MOON_RADIUS muda a
    // fase da lua junto (com raio pequeno o disco de corte engolia tudo).
    float3 tangent = normalize( cross( center, float3( 0.0, 0.0, 1.0 ) ) );
    float3 tang_up = cross( tangent, center );
    float3 offset = normalize( center + ( tangent * 0.62 + tang_up * 0.35 ) * radius );
    float ang2 = acos( clamp( dot( ray, offset ), -1.0, 1.0 ) );

    float edge = radius * 0.06;
    float full  = 1.0 - smoothstep( radius - edge, radius + edge, ang );
    float carve = 1.0 - smoothstep( radius * 0.99 - edge, radius * 0.99 + edge, ang2 );

    disc = float3( 0.99, 0.7, 0.3 ) * clamp( full - carve, 0.0, 1.0 ) * 2.0;

    // Halo: os dois termos do original, agora em queda angular.
    float h1 = 1.0 - smoothstep( radius * 1.2, radius * 11.0, ang );
    float h2 = 1.0 - smoothstep( radius * 1.1, radius *  4.0, ang );
    halo = float3( 0.0, 0.2, 0.7 ) * 0.20 * h1
         + float3( 0.5, 0.5, 0.85 ) * 0.0725 * h2;
}

// ------------------------------------------------------------------- main
void BOR_mainImage( out vec4 color, in vec2 fragCoord )
{
    float3 ray = skyDirFrag( fragCoord );

    float elevation = asin( clamp( ray.z, -1.0, 1.0 ) );
    float azimuth   = atan2( ray.y, ray.x );
    // 0 no horizonte, 1 no zenite -- as MESMAS unidades do position.y de tela
    // do original, e por isso os limiares dele abaixo entram sem reescala.
    float height = saturate( elevation / ( PI * 0.5 ) );

    float loop_phase = frac( BOR_BOREAL_LOOP );
    // Tamanho angular do pixel, para o campo de estrelas nao aliasar.
    float pixel_angle = TAU / max( iResolution.x, 1.0 );

    // ------------------------------------------------------------- aurora
    float recession = 1.0 / ( height * 0.9 + 0.12 );

    float3 boreal =
          float3( 0.1, 1.0, 0.5  ) * BOR_b_cloud( BOR_b_curtain( azimuth, recession, float2( 1.2, 1.0 ), BOR_BOREAL_DRIFT_A, loop_phase ) ) * 0.9
        + float3( 0.1, 0.9, 0.7  ) * BOR_b_cloud( BOR_b_curtain( azimuth, recession, float2( 1.0, 0.7 ), BOR_BOREAL_DRIFT_B, loop_phase ) ) * 0.9
        + float3( 0.75, 0.3, 0.99) * BOR_b_cloud( BOR_b_curtain( azimuth, recession, float2( 0.8, 0.6 ), BOR_BOREAL_DRIFT_C, loop_phase ) ) * 0.5
        + float3( 0.0, 0.99, 0.99) * BOR_b_cloud( BOR_b_curtain( azimuth, recession, float2( 0.9, 0.5 ), BOR_BOREAL_DRIFT_D, loop_phase ) ) * 0.57;

    boreal = BOR_b_smooth_v( boreal, height, 0.5  );
    boreal = BOR_b_smooth_v( boreal, height, 0.35 );
    boreal = BOR_b_smooth_v( boreal, height, 0.27 );
    boreal = BOR_b_smooth_cloud( boreal, height );
    boreal = BOR_b_gamma( boreal, 1.3 );

    // ------------------------------------------------------------ estrelas
    float3 stars = BOR_b_starnest( ray ) + BOR_b_starfield( ray, pixel_angle );
    stars = BOR_b_smooth_v( stars, height, 0.37 );

    // ----------------------------------------------------------------- lua
    float3 moon = float3( 0.0, 0.0, 0.0 ), halo = float3( 0.0, 0.0, 0.0 );
#if BOR_BOREAL_MOON
    BOR_b_moon( ray, moon, halo );
#endif

    // -------------------------------------------------- brilho de horizonte
    float3 glow = float3( 0.0, 0.0, 0.0 );
#if BOR_BOREAL_GLOW
    float pos = 1.0 - height;
    glow = float3( 0.6, 0.3, 0.99 ) * ( pos >  0.45  ? ( pos - 0.45  ) * 0.65 : 0.0 )
         + float3( 0.0, 0.7, 0.99 ) * ( pos >= 0.585 ? ( pos - 0.585 ) * 0.60 : 0.0 )
         + float3( 0.5, 0.99, 0.99) * ( pos >= 0.67  ? ( pos - 0.67  ) * 0.99 : 0.0 );
#endif

    float3 comet = float3( 0.0, 0.0, 0.0 );
#if BOR_BOREAL_COMET
    comet = BOR_b_comet( ray, loop_phase );
#endif

    // ------------------------------------- atenuacoes cruzadas do original
    float ib = clamp( 1.0 - BOR_b_intensity( boreal ) * 3.0, 0.0, 1.0 ); ib *= ib;
    float im = 1.0 - BOR_b_intensity( moon );
    float ih = 1.0 - BOR_b_intensity( halo ) * 8.0;
    float is = 1.0 - BOR_b_intensity( glow ) * 6.0;

    float3 sky = ( ( moon + halo ) * ib * ib ) * is * is
               + glow
               + comet
               + stars * ib * ib * im * im * ih * ih * is * is;

    float3 display = boreal + sky;

    // O `* ground` do original virou apagamento no horizonte: o skybox nao
    // pinta terreno, a geometria do mapa e que ocupa essa parte.
    // Faixa simetrica em torno do horizonte. Com 1.5 grau isto virava uma
    // linha preta cortando o brilho de horizonte no meio do gradiente.
    float horizon_band = PI * BOR_BOREAL_HORIZON / 180.0;
    float horizon = smoothstep( -horizon_band, horizon_band, elevation );
    display = saturate( display ) * horizon;

    // Saida do ShaderToy e display-referred; o skyrender codifica linear ->
    // sRGB no PNG. Sem desfazer, a gamma entra duas vezes.
    float3 linear_color = display <= 0.04045 ? display / 12.92 : pow( ( display + 0.055 ) / 1.055, 2.4 );

    color = vec4( max( linear_color, 0.0 ), 1.0 );
}

float3 BOR_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 6.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    BOR_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
