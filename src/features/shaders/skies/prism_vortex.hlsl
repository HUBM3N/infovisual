// =============================================================================
// [11] Prism Vortex  (from prism_vortex.hlsl)
// =============================================================================
// Original rainbow spiral study inspired by Colors Embody (Peace).
// Visual reference: https://www.shadertoy.com/view/lffyWf
// Flat UV bake. No reference source or external texture copied.
float3 PRI_spectrum(float h) {
    float3 c = abs(fract(h + float3(0, 0.6666667, 0.3333333))*6.0 - 3.0);
    return saturate(c - 1.0);
}
float3 PRI_decodePalette(float3 c) {
    return float3(c.r<=0.04045?c.r/12.92:pow((c.r+0.055)/1.055,2.4),
                  c.g<=0.04045?c.g/12.92:pow((c.g+0.055)/1.055,2.4),
                  c.b<=0.04045?c.b/12.92:pow((c.b+0.055)/1.055,2.4));
}
void PRI_mainImage(out float4 fragColor, in float2 fragCoord) {
    float2 p = (fragCoord/iResolution.xy - 0.5)*2.2;
    float r = length(p);
    float phase = TAU*iLoop;
    float angle = atan2(p.y,p.x);
    float winding = angle + 7.0*sqrt(r+0.015) - phase;
    float ripple = 0.18*sin(5.0*angle + 16.0*r + phase);
    float ribbon = 0.5 + 0.5*sin(3.0*winding + ripple);
    float strands = 0.5 + 0.5*sin(15.0*winding + 2.5*sin(3.0*angle+phase));
    float mask = smoothstep(0.24,0.78,ribbon);
    float envelope = smoothstep(0.015,0.12,r)*(1.0-smoothstep(0.60,0.98,r));
    float hue = 1.3*r + 0.36*sin(3.0*winding) + 0.23*strands + 0.18*sin(phase);
    float3 color = PRI_spectrum(hue);
    color = lerp(color, float3(1,1,1), 0.5*pow(strands,12.0)*mask);
    color *= (0.10 + 0.90*mask)*(0.45+0.55*strands)*envelope;
    fragColor=float4(PRI_decodePalette(saturate(color)),1);
}

float3 PRI_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    PRI_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
