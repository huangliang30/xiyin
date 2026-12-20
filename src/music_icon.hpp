#pragma once
// One PNG-backed ICON group for Explorer, the window class and the sidebar.
// Loading the embedded frame avoids shipping a loose image or using QQ's cache.
#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <imgui.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace music::brand {
inline constexpr WORD iconId=101;

// No LR_SHARED: the caller owns the handle and releases it with DestroyIcon.
inline HICON windowIcon(int side) {
    return static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(iconId),
                                         IMAGE_ICON,side,side,LR_DEFAULTCOLOR));
}

class Mark {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view_;
    ID3D11Device* owner_=nullptr;
    int side_=0;

    void load(ID3D11Device* device,int side) {
        using Microsoft::WRL::ComPtr;
        HMODULE mod=GetModuleHandleW(nullptr);
        const auto group=FindResourceW(mod,MAKEINTRESOURCEW(iconId),RT_GROUP_ICON);
        if(!group)return;
        const auto dir=static_cast<BYTE*>(LockResource(LoadResource(mod,group)));
        if(!dir)return;
        const int frame=LookupIconIdFromDirectoryEx(dir,TRUE,side,side,LR_DEFAULTCOLOR);
        if(frame<=0)return;
        const auto image=FindResourceW(mod,MAKEINTRESOURCEW(frame),RT_ICON);
        if(!image)return;
        auto* data=static_cast<BYTE*>(LockResource(LoadResource(mod,image)));
        const DWORD bytes=SizeofResource(mod,image);
        if(!data||!bytes)return;

        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> png;
        ComPtr<IWICBitmapFrameDecode> pixels;
        ComPtr<IWICFormatConverter> rgba;
        UINT w=0,h=0;
        if(FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&wic)))||
           FAILED(wic->CreateStream(&stream))||FAILED(stream->InitializeFromMemory(data,bytes))||
           FAILED(wic->CreateDecoderFromStream(stream.Get(),nullptr,WICDecodeMetadataCacheOnDemand,&png))||
           FAILED(png->GetFrame(0,&pixels))||FAILED(pixels->GetSize(&w,&h))||!w||w!=h||w>256||
           FAILED(wic->CreateFormatConverter(&rgba))||
           FAILED(rgba->Initialize(pixels.Get(),GUID_WICPixelFormat32bppRGBA,WICBitmapDitherTypeNone,
                                   nullptr,0,WICBitmapPaletteTypeCustom)))return;
        std::vector<std::uint8_t> buf(4u*w*h);
        if(FAILED(rgba->CopyPixels(nullptr,4u*w,UINT(buf.size()),buf.data())))return;

        D3D11_TEXTURE2D_DESC tex{};
        tex.Width=w;tex.Height=h;tex.ArraySize=tex.MipLevels=tex.SampleDesc.Count=1;
        tex.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        tex.Usage=D3D11_USAGE_IMMUTABLE;tex.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA init{buf.data(),w*4,0};
        ComPtr<ID3D11Texture2D> resource;
        if(SUCCEEDED(device->CreateTexture2D(&tex,&init,&resource)))
            device->CreateShaderResourceView(resource.Get(),nullptr,&view_);
    }
public:
    ImTextureID get(ID3D11Device* device,float pixels) {
        if(!device)return ImTextureID{};
        const int side=std::clamp(int(std::lround(pixels)),16,256);
        if(side!=side_||device!=owner_){
            view_.Reset();side_=side;owner_=device;
            load(device,side);
        }
        return reinterpret_cast<ImTextureID>(view_.Get());
    }
};
} // namespace music::brand
