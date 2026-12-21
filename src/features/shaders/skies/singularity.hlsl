// =============================================================================
// [6] Singularity  (from singularity.hlsl)
// =============================================================================
// Singularity -- adaptacao de "Singularity [381]" por @XorDev, 2025-03-06.
// Original: https://www.shadertoy.com/view/3csSWB
// CC BY-NC-SA 3.0 (padrao do Shadertoy; ver singularity.LICENSE.md).
// Mudancas (2026-09-09): GLSL -> HLSL; o plano de tela do original virou
// projecao estereografica do ceu com campo distante limitado; animacao
// fechada em loop; saida display-referred convertida para linear.
//
// O nucleo (skew de perspectiva, rotacao log-espiral, as 9 ondas, o anel de
// acrecao e a colorizacao) esta byte a byte na mesma ordem do original --
// so o de-onde-vem-o-p mudou.

#ifndef SIN_SING_LOOP
#define SIN_SING_LOOP iLoop
#endif

// Onde a singularidade fica no ceu. Convencao Z-up (Source).
#ifndef SIN_SING_ELEVATION
#define SIN_SING_ELEVATION 27.0
#endif
#ifndef SIN_SING_AZIMUTH
#define SIN_SING_AZIMUTH 0.0
#endif

// Quanto do plano do original cabe na abobada. >1 ENCOLHE o objeto no ceu
// (para o mesmo angulo, amostra mais longe do centro do shader).
// 1.0 = o disco ocupa ~106 graus de ceu, que le como "o mundo inteiro e o
// buraco negro"; 1.40 poe ele em ~79 graus, escolhido no preview.
#ifndef SIN_SING_SCALE
#define SIN_SING_SCALE 1.40
#endif

// Voltas do espiral e ciclos da turbulencia por ciclo do flipbook. O original
// gira a 0.2 rad/s e ondula a 1.0 rad/s (razao 1:5); num loop de poucos
// segundos essa razao vira fervura. Os dois sao inteiros, entao QUALQUER par
// fecha a costura -- e so escolha de ritmo. Ver singularity.LICENSE.md.
//
// SPIN_TURNS 0 e deliberado: o espiral fica PARADO no ceu e so a turbulencia
// anda. Sem isso o disco inteiro gira, e num loop curto a volta chama atencao.
#ifndef SIN_SING_SPIN_TURNS
#define SIN_SING_SPIN_TURNS 0.0
#endif
#ifndef SIN_SING_WAVE_CYCLES
#define SIN_SING_WAVE_CYCLES 3.0
#endif

// Teto do raio no plano do shader. O campo distante do original cresce como
// exp(0.6*c.x): sem teto, a metade +diagonal da esfera estoura em branco puro.
// tanh e identidade perto do centro, entao nao dobra nada do disco.
#ifndef SIN_SING_PLANE_LIMIT
#define SIN_SING_PLANE_LIMIT 3.0
#endif

// Banda angular (graus) onde o campo apaga para espaco vazio. Existe porque
// uma imagem 2D nao periodica nao cobre a esfera: sem isto, o antipoda vira um
// ponto de pinca onde todo o circulo externo colapsa. Apagando antes, a regiao
// fica preta uniforme e a descontinuidade deixa de existir.
#ifndef SIN_SING_FADE_BEGIN
#define SIN_SING_FADE_BEGIN 105.0
#endif
#ifndef SIN_SING_FADE_END
#define SIN_SING_FADE_END 155.0
#endif

void SIN_mainImage( out vec4 color, in vec2 fragCoord )
{
    float2 p;
    float theta;

#ifdef SING_PREVIEW
    // Enquadramento original do ShaderToy, para conferir o porte contra a
    // referencia. Nao usado no bake.
    p = ( fragCoord + fragCoord - iResolution.xy ) / iResolution.y / 0.7;
    theta = 0.0;
#else
    float3 ray = skyDirFrag( fragCoord );

    const float elevation = PI * SIN_SING_ELEVATION / 180.0;
    const float azimuth   = PI * SIN_SING_AZIMUTH / 180.0;
    float3 center = float3( cos( elevation ) * cos( azimuth ),
                            cos( elevation ) * sin( azimuth ),
                            sin( elevation ) );
    // Base tangente com Z do mundo como referencia de "cima": o objeto nao
    // rola conforme muda a elevacao.
    float3 right = normalize( cross( float3( 0.0, 0.0, 1.0 ), center ) );
    float3 up    = cross( center, right );

    float2 tangent = float2( dot( ray, right ), dot( ray, up ) );
    float  sine    = length( tangent );
    theta = atan2( sine, dot( ray, center ) );
    float2 unit = sine > 1e-6 ? tangent / sine : float2( 1.0, 0.0 );

    // Estereografica: conforme, entao o espiral e o anel guardam EXATAMENTE a
    // forma do original perto do centro -- que e o que se olha. Uma azimutal
    // equidistante (theta linear) seria mais barata e esmagaria o disco.
    float radius = 2.0 * tan( min( theta, PI * 0.999 ) * 0.5 ) * SIN_SING_SCALE;
    p = unit * SIN_SING_PLANE_LIMIT * tanh( radius / SIN_SING_PLANE_LIMIT );
#endif

    // --- daqui para baixo e o shader do Xor, so reordenado para HLSL ---

    // Vetor diagonal do skew. GLSL "v * mat2(a,b,c,d)" = (v.x*a+v.y*b,
    // v.x*c+v.y*d): as mat2 do original sao column-major, entao as linhas
    // abaixo ja estao transpostas.
    const float2 d = float2( -1.0, 1.0 );
    float2 b = p - 0.2 * d;
    float  k = 0.1 + 0.2 / max( dot( b, b ), 1e-6 );
    float2 c = float2( p.x + p.y, ( p.y - p.x ) / k );

    float a = max( dot( c, c ), 1e-12 );

    // cos(t+33) ~ -sin(t) e cos(t+11) ~ +sin(t): o original monta a rotacao
    // com essas constantes, e elas sao levemente fora de fase de proposito.
    // Mantidas cruas -- trocar por -sin/+sin muda a assimetria do espiral.
    float angle = 0.5 * log( a ) + TAU * SIN_SING_SPIN_TURNS * frac( SIN_SING_LOOP );
    float2 v = float2( c.x * cos( angle )        + c.y * cos( angle + 33.0 ),
                       c.x * cos( angle + 11.0 ) + c.y * cos( angle ) ) * 5.0;

    // Fase das ondas: no original e iTime cru; aqui fecha em N ciclos.
    float wave = TAU * SIN_SING_WAVE_CYCLES * frac( SIN_SING_LOOP );

    float2 w = float2( 0.0, 0.0 );
    // O for do original e "i = .2; i++ < 9.", com o corpo vendo i = 1.2 .. 9.2
    // (9 passadas) e o acumulo de w acontecendo DEPOIS do corpo.
    float i = 0.2;
    [loop] for ( int step = 0; step < 9; ++step )
    {
        i += 1.0;
        v += 0.7 * sin( v.yx * i + wave ) / i + 0.5;
        w += 1.0 + sin( v );
    }

    // Raio do disco de acrecao. 3.+d = (2,4).
    float ring = length( sin( v / 0.3 ) * 0.4 + c * float2( 2.0, 4.0 ) );

    float4 numerator = exp( c.x * float4( 0.6, -0.4, -1.0, 0.0 ) );
    float4 denominator = float4( w.x, w.y, w.y, w.x )        // coloracao das ondas
                       * ( 2.0 + ring * ring / 4.0 - ring )  // brilho do disco
                       * ( 0.5 + 1.0 / a )                   // escuridao do centro
                       * ( 0.03 + abs( length( p ) - 0.7 ) );// realce da borda
    float3 display = saturate( 1.0 - exp( -numerator / max( denominator, 1e-6 ) ) ).rgb;

#ifdef SING_PREVIEW
    float fade = 1.0;
#else
    float fade = 1.0 - smoothstep( PI * SIN_SING_FADE_BEGIN / 180.0,
                                   PI * SIN_SING_FADE_END / 180.0, theta );
#endif

    // A saida do ShaderToy ja e display-referred, e o skyrender codifica
    // linear -> sRGB no PNG. Sem desfazer aqui, a gamma entra duas vezes e o
    // preto do centro sobe para cinza.
    float3 linear_color;
    [unroll] for ( int channel = 0; channel < 3; ++channel )
        linear_color[channel] = display[channel] <= 0.04045
            ? display[channel] / 12.92
            : pow( ( display[channel] + 0.055 ) / 1.055, 2.4 );

    color = vec4( max( linear_color, 0.0 ) * fade, 1.0 );
}

float3 SIN_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    SIN_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
