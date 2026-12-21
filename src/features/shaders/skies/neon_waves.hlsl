// =============================================================================
// [8] Vortex  (from vortex.hlsl)
// =============================================================================
// Vortex — volumetrico de poucos passos, adaptado para CEU (equiretangular).
//
// Implementacao propria da tecnica descrita publicamente em shaders do genero
// "abstract vortex": raymarch curto por um volume de ruido VTX_gyroid, glow
// acumulado por passo, cor iterativa e tonemap ACES.
//
// DIFERENCA IMPORTANTE em relacao ao original de tela: la a camera VOA por um
// tunel. Aqui o observador esta parado no centro e olha em volta, entao o
// "tunel" vira um EIXO do ceu — o vortice aparece no zenite e no nadir, e o
// horizonte fica sendo a parede. Enquadramento diferente, mesma linguagem.
//
// LOOP COSTURADO: o VTX_gyroid tem periodo 2*PI. Deslocando o volume exatamente um
// periodo ao longo do set, o ultimo quadro coincide com o primeiro. Por isso a
// animacao usa iLoop e nao iTime.

float2 VTX_rot2( float2 v, float a )
{
    float s = sin( a ), c = cos( a );
    return float2( c * v.x - s * v.y, s * v.x + c * v.y );
}

// Aproximacao ACES de Narkowicz. Segura as altas do glow acumulado sem lavar a
// cor; sem tonemap o volumetrico satura em branco assim que soma alguns passos.
float3 VTX_aces( float3 x )
{
    const float a = 2.51, b = 0.03, c = 2.43, d = 0.59, e = 0.14;
    return saturate( ( x * ( a * x + b ) ) / ( x * ( c * x + d ) + e ) );
}

// Gyroid: superficie triplamente periodica. Periodo 2*PI em cada eixo — e essa
// periodicidade que torna o loop costurado possivel de graca.
float VTX_gyroid( float3 p )
{
    return dot( sin( p ), cos( p.yzx ) );
}

void VTX_mainImage( out vec4 fragColor, in vec2 fragCoord )
{
    float3 rd = skyDirFrag( fragCoord );
    float phase = TAU * iLoop;

    float3 col = float3( 0.0, 0.0, 0.0 );

    // Poucos passos de proposito: a profundidade vem do movimento, da
    // turbulencia e do contraste de cor, nao de resolver o volume.
    const int steps = 14;
    float t = 0.35;

    [loop]
    for ( int i = 0; i < steps; ++i )
    {
        float3 p = rd * t;

        // Deslocamento de exatamente um periodo do VTX_gyroid ao longo do ciclo.
        p.z += phase;

        // Torcao dependente da distancia: e o que cria o vortice. Sem isto o
        // volume e so uma nuvem; com isto ele espirala em torno do eixo Z.
        // A rotacao usa 'phase' INTEIRO (uma volta completa por ciclo). Com
        // phase*0.5 dava meia volta e o ultimo quadro nao emendava no primeiro.
        p.xy = VTX_rot2( p.xy, t * 0.45 + phase );

        // Turbulencia. O abs() e o que salva a costura aqui: deslocar p.z de
        // 2*PI inverte o sinal do seno, e o modulo devolve o mesmo valor.
        float turb = abs( sin( p.z * 0.5 + phase ) );

        // Escalas 1 e 2, NAO 1.35 e 2.71. O VTX_gyroid tem periodo 2*PI, mas quem
        // decide a costura e o argumento JA ESCALADO: com escala 1.35 o passo
        // de 2*PI em p.z virava 2.7*PI, que nao e periodo, e o ciclo dava um
        // salto visivel ao reiniciar. Escala inteira mantem o periodo.
        float d = VTX_gyroid( p ) + 0.5 * VTX_gyroid( p * 2.0 + turb );

        // Piso baixo com inclinacao alta: da filamento nitido (brilho forte so
        // onde d cruza zero) em vez de nevoa uniforme. E o piso, nao o ganho
        // global, que controla o contraste deste shader.
        float s = abs( d ) * 1.6 + 0.10;

        // Cor iterativa. A fase por passo tem que percorrer MENOS de uma volta
        // ao longo do raymarch: com 0.42 por passo, 14 passos varriam ~5.9 rad
        // e os tres canais somavam o mesmo valor — a cor se cancelava e sobrava
        // cinza. Com 0.16 a varredura fica em ~2.2 rad e a paleta sobrevive.
        float radial = length( p.xy ) * 0.55;
        float3 tone = 1.0 + sin( float3( 3.4, 1.7, 0.0 ) + float( i ) * 0.16 + radial );

        // Atenuacao com a distancia: sem ela os 14 passos pesam igual e a
        // imagem perde profundidade, virando uma media.
        col += tone / s * exp( -t * 0.22 );

        t += 0.30;
    }

    // Ganho global — o botao para ajustar o brilho geral. Mexa aqui primeiro.
    col *= 0.020;

    // Fundo frio para o volume ter contra o que contrastar. O gradiente segue o
    // eixo do vortice (z), reforcando a leitura de zenite/nadir.
    float up = saturate( rd.z * 0.5 + 0.5 );
    float3 bg = lerp( float3( 0.030, 0.020, 0.055 ),
                      float3( 0.004, 0.008, 0.022 ), pow( up, 0.6 ) );
    col += bg;

    fragColor = vec4( VTX_aces( col ), 1.0 );
}

float3 VTX_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    VTX_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
