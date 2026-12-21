// =============================================================================
// [5] Sharingan  (from sharingan.hlsl)
// =============================================================================
// Sharingan sky, 2026-09-05. Personal/non-commercial adaptation.
// Mangekyo/tomoe construction adapted from sharingan_Itachi by Learner_CC
// (CC, 2020): https://www.shadertoy.com/view/3ddfWX -- CC BY-NC-SA 3.0.
// Additional visual references: https://www.shadertoy.com/view/NXjGWV
// and https://www.youtube.com/shorts/WgBlu6KwzjA (not sampled/copied media).
// New sky projection, eyelids, veins, blood animation and shading.
// See sharingan.LICENSE.md for attribution and modification details.
#ifndef SHA_SHARINGAN_LOOP
#define SHA_SHARINGAN_LOOP iLoop
#endif

float2 SHA_eyeRotate(float2 p,float a)
{
    float c=cos(a),s=sin(a);
    return float2(c*p.x+s*p.y,-s*p.x+c*p.y);
}
float SHA_itachiCircle(float2 p,float r)
{
    return 1.0-smoothstep(.9*r,r,length(p)-r);
}
float SHA_itachiSemi(float2 p,float r)
{
    return SHA_itachiCircle(p,r)*step(0.0,p.y);
}
float SHA_itachiTomoe(float2 p,float progress)
{
    float v=SHA_itachiCircle(p,.2-.1*progress);
    v+=SHA_itachiSemi(p+float2(-.2-.2*progress,0),.3);
    v-=SHA_itachiSemi(p+float2(-.6,0),.15+.05*progress);
    return step(1.0,v);
}
float SHA_itachiPattern(float2 p,float progress)
{
    float value=SHA_itachiCircle(p,.5);
    float2 q=(3.0-2.0*progress)*p;
    float2 offset=-(1.5-1.4*progress)*float2(cos(PI/3.0),sin(PI/3.0));
    value-=SHA_itachiTomoe(SHA_eyeRotate(q,PI)+offset,progress);
    value-=SHA_itachiTomoe(SHA_eyeRotate(q,5.0*PI/3.0)+offset,progress);
    value-=SHA_itachiTomoe(SHA_eyeRotate(q,-5.0*PI/3.0)+offset,progress);
    value-=(1.0-4.0*progress)*SHA_itachiCircle(p,.06);
    value-=(SHA_itachiCircle(p,.28)-SHA_itachiCircle(p,.25))*(1.0-progress);
    value-=SHA_itachiCircle(p,.48)-SHA_itachiCircle(p,.45);
    return saturate(value);
}
float SHA_eyeSegment(float2 p,float2 a,float2 b)
{
    float2 d=b-a;
    return length(p-a-d*saturate(dot(p-a,d)/max(dot(d,d),.00001)));
}
float SHA_eyeVeins(float2 p,float aa)
{
    float veins=0;
    [unroll] for(int side=-1;side<=1;side+=2)
    {
        float2 q=float2(p.x*float(side),p.y);
        [loop] for(int j=0;j<6;++j)
        {
            float id=float(j);
            float2 start=float2(.77,-.19+id*.071);
            float2 end=float2(.30+.04*cos(id*3.0),-.26+id*.105);
            float distance=1;
            float2 previous=start;
            [unroll] for(int k=1;k<=5;++k)
            {
                float f=float(k)/5.0;
                float2 next=lerp(start,end,f);
                next+=float2(.014*sin(id*7.0+float(k)*3.1),.018*sin(id*3.0+float(k)*2.7))*sin(PI*f);
                distance=min(distance,SHA_eyeSegment(q,previous,next));
                float2 branch=next+float2(-.045,.045*cos(id*4.0+float(k)));
                distance=min(distance,SHA_eyeSegment(q,lerp(previous,next,.55),branch));
                previous=next;
            }
            veins=max(veins,1.0-smoothstep(.0008,.002+aa,distance));
        }
    }
    return veins;
}
float SHA_eyeLower(float x,float opening)
{
    float shape=pow(saturate(1.0-(x/.78)*(x/.78)),.8);
    return -.28*shape*opening;
}
float3 SHA_renderSharingan(float2 p,float loopValue)
{
    float cycle=frac(loopValue);
    float opening=smoothstep(.025,.14,cycle)*(1.0-smoothstep(.88,.98,cycle));
    float visibility=smoothstep(0,.025,cycle)*(1.0-smoothstep(.975,1.0,cycle));
    float phase=TAU*cycle;
    float2 worldP=p;
    p=SHA_eyeRotate(p,.14);
    float aa=max(fwidth(p.x),fwidth(p.y))*1.15+.0004;
    float sideShape=pow(saturate(1.0-(p.x/.78)*(p.x/.78)),.65);
    float upper=.30*sideShape*opening;
    float lower=SHA_eyeLower(p.x,opening);
    float socketDistance=max(max(p.y-upper,lower-p.y),abs(p.x)-.78);
    float socket=(1.0-smoothstep(-aa,aa,socketDistance))*smoothstep(.003,.03,opening);
    float edge=min(abs(p.y-upper),abs(p.y-lower));
    float edgeLimit=1.0-smoothstep(.77,.80,abs(p.x));
    float outline=(1.0-smoothstep(.004,.009+aa,edge))*edgeLimit;
    float halo=exp(-edge*70.0)*edgeLimit;
    float3 color=float3(.085,.0008,.002)*halo+float3(.36,.007,.018)*outline;

    // Slightly shaded sclera, no face or skin outside the isolated eye.
    float shading=saturate(1.0-.7*abs(p.x)-.45*abs(p.y)/.30);
    float3 sclera=lerp(float3(.36,.29,.25),float3(.77,.73,.62),shading);
    sclera=lerp(sclera,float3(.33,.018,.025),SHA_eyeVeins(p,aa)*.78);
    float2 irisPos=p-float2(.016*sin(phase),.008*sin(2.0*phase));
    float radius=length(irisPos);
    float irisMask=1.0-smoothstep(.305-aa,.305+aa,radius);
    float transition=smoothstep(.22,.39,cycle);
    float angle=TAU*smoothstep(.13,.77,cycle);
    float2 irisUV=SHA_eyeRotate(irisPos/.305,angle);
    float pattern=SHA_itachiPattern(irisUV,transition);
    float striation=.5+.5*sin(atan2(irisPos.y,irisPos.x)*100.0+radius*140.0);
    float red=.50+.28*saturate(1.0-radius/.305)+.04*striation;
    float3 iris=lerp(float3(.004,.001,.003),float3(red,.01,.034),pattern);
    float rim=1.0-smoothstep(.008,.019,abs(radius-.298));
    iris=lerp(iris,float3(.024,.0005,.003),rim*.85);
    float glint=exp(-dot(irisPos-float2(-.085,.125),irisPos-float2(-.085,.125))*3300.0);
    iris+=glint*float3(.26,.095,.10);
    float3 eyeColor=lerp(sclera,iris,irisMask);
    color=lerp(color,eyeColor,socket);
    color+=float3(.16,.001,.004)*outline;

    // Two blood trails grow downward in world-up coordinates, then fade
    // with the closing eye. Their reset occurs only while invisible.
    float bloodProgress=smoothstep(.34,.82,cycle);
    float bloodFade=smoothstep(.29,.35,cycle)*(1.0-smoothstep(.87,.98,cycle));
    [unroll] for(int j=0;j<2;++j)
    {
        float rootX=j==0 ? -.53 : .48;
        float rootY=SHA_eyeLower(rootX,opening)-.004;
        float2 worldRoot=SHA_eyeRotate(float2(rootX,rootY),-.14);
        rootX=worldRoot.x;
        rootY=worldRoot.y;
        float down=rootY-worldP.y;
        float extent=(j==0 ? .40 : .29)*bloodProgress;
        float path=rootX+.011*sin(down*17.0+float(j)*2.0)*smoothstep(0,.07,down);
        float width=(j==0 ? .014 : .011)*(1.0-.5*saturate(down/max(extent,.001)));
        width+=.003*pow(.5+.5*sin(down*55.0-phase*3.0),3.0);
        float trail=(1.0-smoothstep(width,width+aa,abs(worldP.x-path)))
                    *smoothstep(-.015,.005,down)*(1.0-smoothstep(extent-aa,extent+aa,down));
        float2 tip=float2(rootX+.011*sin(extent*17.0+float(j)*2.0),rootY-extent);
        float drop=1.0-smoothstep(.012,.016+aa,length((worldP-tip)*float2(1,.7)));
        trail=max(trail,drop*bloodProgress);
        float shine=exp(-pow((worldP.x-path+.004)/.003,2.0))*.1;
        color=lerp(color,float3(.33+shine,.004,.016),trail*bloodFade);
    }
    return saturate(color)*visibility;
}
void SHA_mainImage(out vec4 color,in vec2 fragCoord)
{
    float3 ray=skyDirFrag(fragCoord);
    const float elevation=50.0*PI/180.0;
    float front=dot(ray,float3(0,cos(elevation),sin(elevation)));
    float2 p=float2(ray.x,dot(ray,float3(0,-sin(elevation),cos(elevation))))/max(front,.001);
#ifdef SHARINGAN_PREVIEW
    p=(2.0*fragCoord-iResolution.xy)/iResolution.y*.75;
    front=1.0;
#endif
    float3 displayColor=0;
    if(front>.1 && abs(p.x)<1.0 && abs(p.y)<1.15)
        displayColor=SHA_renderSharingan(p,SHA_SHARINGAN_LOOP);
    float3 linearColor;
    [unroll] for(int k=0;k<3;++k)
        linearColor[k]=displayColor[k]<=.04045 ? displayColor[k]/12.92
            : pow((displayColor[k]+.055)/1.055,2.4);
    color=vec4(linearColor,1);
}

float3 SHA_EvaluateSky(float3 direction, float time)
{
    float2 fc = SR_Begin(direction, time, 4.0000 * SR_Slider(2, 0.25, 1.0, 4.0));
    float4 color = float4(0.0, 0.0, 0.0, 1.0);
    SHA_mainImage(color, fc);
    return max(color.rgb, 0.0);
}
