#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "ambient_frame.hpp"

namespace music {

class AmbientRenderer {
    template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11VertexShader> vertex;
    Ptr<ID3D11PixelShader> pixel;
    Ptr<ID3D11Buffer> constants;
    Ptr<ID3D11BlendState> blend;
    Ptr<ID3D11RasterizerState> raster;
    bool tried=false, ready=false;
    static constexpr char shader[]=R"hlsl(
cbuffer Params : register(b0) {
    float4 art;
    float4 viewport; // width, height, bottom, physical pixels per UI unit
    float4 motion;   // phase, pulse, mode, reveal
    float4 primary;  // rgb + dark
    float4 secondary;// rgb + stacked
};
float4 VS(uint id:SV_VertexID):SV_Position {
    float2 u=float2((id<<1)&2,id&2);
    return float4(u.x*2.-1.,1.-u.y*2.,0.,1.);
}
float glow(float x,float width) {
    float s=saturate(1.-abs(x)/width);
    return s*s*(3.-2.*s);
}
float noise(float2 pos) {
    // A fixed, sub-LSB screen-space dither reduces 8-bit gradient contouring.
    return frac(52.9829189*frac(dot(floor(pos),float2(.06711056,.00583715))))-.5;
}
float4 PS(float4 pos:SV_Position):SV_Target {
    float2 uv=pos.xy/viewport.xy;
    float y=pos.y/max(1.,viewport.z);
    if(y>=1.)discard;
    float p=motion.x,pulse=motion.y;
    float3 tint;
    float opacity;
    if(motion.z<2.5) {
        float2 xy=(uv-art.xy)/max(art.zw,float2(.06,.08));
        float lean=.48+.10*sin(p), drift=.19*sin(p+.56);
        float t=(xy.x+.42*xy.y-drift)/(1.+.12*pulse);
        float bend=xy.y+lean*xy.x+.43+.13*cos(p-1.1)+.13*t*t;
        float echo=xy.y-.36*xy.x-.41+.19*drift-.08*t*t;
        float extent=glow(t,1.68);
        float pane=extent*glow(bend-.14,.73);
        float fold=extent*glow(echo+.18,.84)*.77;
        float lip=extent*extent*glow(bend+.225,.155+.032*pulse);
        float cloud=glow(xy.y-.12,1.39)*glow(xy.x+.24-drift,1.65);
        float3 pearl=float3(.84,.89,1.);
        tint=lerp(lerp(primary.rgb,pearl,.22),lerp(secondary.rgb,pearl,.25),fold/(pane+fold+.001));
        tint=lerp(tint,pearl,.43*lip);
        float safe=secondary.a>.5?1.-.91*smoothstep(.18,.43,xy.y-.45):
                                  1.-.91*smoothstep(.47,.81,uv.x);
        float fade=smoothstep(0.,.16,y)*smoothstep(0.,.18,1.-y);
        float coverage=saturate((.78*pane+.30*fold+.08*lip)*safe*fade);
        float colorAlpha=(.25*pane+.19*fold+.14*cloud+.24*lip)*safe*fade;
        opacity=min(.70,colorAlpha*1.38+coverage*.22);
    } else {
        float x=uv.x;
        float center=.7+.085*sin(p)-(.48+.045*sin(p))*x+.095*cos(p)*sin(5.*x+p);
        float delta=y-center;
        float haze=glow(delta+.11,.43),halo=glow(delta-.042,.19);
        float veil=glow(delta+.038,.105),lip=glow(delta+.064,.047);
        float3 deep=lerp(float3(.07,.13,.18),secondary.rgb,.60);
        float3 rim=lerp(primary.rgb,float3(.79,.91,.94),.44);
        tint=lerp(lerp(deep,secondary.rgb,saturate(.28+halo*.58)),rim,saturate(veil*.49+lip*.37));
        float safe=secondary.a>.5?1.-.62*smoothstep(.37,.80,y):1.-.66*smoothstep(.43,.97,x);
        float fade=smoothstep(0.,.22,y)*(.58+.42*smoothstep(0.,.30,1.-y));
        opacity=min(.68,(haze*.18+halo*.22+veil*.16+lip*.09)*(.94+pulse*.08)
                    *1.47*safe*fade);
    }
    // An opaque, album-colored stage. The user's wallpaper is never sampled.
    float pool=glow(uv.x-.26,.8)*glow(uv.y-.34,.89);
    float edgeFalloff=smoothstep(.34,.94,length((uv-float2(.44,.41))*float2(1.16,1.0)));
    float3 darkBase=float3(.052,.062,.086);
    float3 hue=lerp(primary.rgb,secondary.rgb,smoothstep(.12,.93,uv.x*.73+uv.y*.37));
    float3 stage=lerp(darkBase,hue,.043+pool*.205)*(1.-.23*edgeFalloff);
    float3 c=lerp(stage,tint,opacity*.83);
    return float4(saturate(c+noise(pos.xy)*(.97/255.)),motion.w);
}
)hlsl";
public:
    bool initialize(ID3D11Device* dev) {
        if(tried)return ready;
        tried=true;
        Ptr<ID3DBlob> vs,ps;
        if(FAILED(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"VS","vs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&vs,nullptr))||
           FAILED(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"PS","ps_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&ps,nullptr)))return false;
        if(FAILED(dev->CreateVertexShader(vs->GetBufferPointer(),vs->GetBufferSize(),nullptr,&vertex))||
           FAILED(dev->CreatePixelShader(ps->GetBufferPointer(),ps->GetBufferSize(),nullptr,&pixel)))return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth=sizeof(AmbientFrame); cb.Usage=D3D11_USAGE_DEFAULT; cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        if(FAILED(dev->CreateBuffer(&cb,nullptr,&constants)))return false;
        D3D11_BLEND_DESC b{};
        auto& target=b.RenderTarget[0];
        target.BlendEnable=TRUE; target.SrcBlend=D3D11_BLEND_SRC_ALPHA; target.DestBlend=D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOp=D3D11_BLEND_OP_ADD; target.SrcBlendAlpha=D3D11_BLEND_ONE; target.DestBlendAlpha=D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOpAlpha=D3D11_BLEND_OP_ADD;target.RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
        if(FAILED(dev->CreateBlendState(&b,&blend)))return false;
        D3D11_RASTERIZER_DESC r{};
        r.FillMode=D3D11_FILL_SOLID;r.CullMode=D3D11_CULL_NONE;r.DepthClipEnable=TRUE;r.ScissorEnable=TRUE;
        if(FAILED(dev->CreateRasterizerState(&r,&raster)))return false;
        return ready=true;
    }
    void draw(ID3D11DeviceContext* ctx,const AmbientFrame& frame,const D3D11_RECT& clip) {
        if(!ready||clip.left>=clip.right||clip.top>=clip.bottom)return;
        ctx->UpdateSubresource(constants.Get(),0,nullptr,&frame,0,0);
        auto* cb=constants.Get();
        ctx->IASetInputLayout(nullptr);ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vertex.Get(),nullptr,0);ctx->PSSetShader(pixel.Get(),nullptr,0);
        ctx->PSSetConstantBuffers(0,1,&cb);
        ctx->OMSetBlendState(blend.Get(),nullptr,0xffffffffu);
        ctx->RSSetState(raster.Get());ctx->RSSetScissorRects(1,&clip);
        ctx->Draw(3,0);
        // The next draw-list callback restores ImGui's entire render state.
    }
};
}

