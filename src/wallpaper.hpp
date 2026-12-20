#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>
#include <filesystem>
#include <cwctype>
#include <fstream>
#include <shobjidl.h>
#include <wrl/client.h>

namespace music::wallpaper {
inline std::filesystem::path selectFile(HWND hwnd) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IFileOpenDialog> dialog;
    if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog))))return {};
    FILEOPENDIALOGOPTIONS options{};
    if(SUCCEEDED(dialog->GetOptions(&options)))dialog->SetOptions(options|FOS_FORCEFILESYSTEM|FOS_FILEMUSTEXIST|FOS_PATHMUSTEXIST|FOS_DONTADDTORECENT|FOS_NOCHANGEDIR);
    const COMDLG_FILTERSPEC filters[]={{L"图片（PNG、JPEG、BMP）",L"*.png;*.jpg;*.jpeg;*.bmp"}};
    dialog->SetFileTypes(1,filters);dialog->SetTitle(L"选择戏音背景图");
    if(FAILED(dialog->Show(hwnd)))return {};
    ComPtr<IShellItem> item;PWSTR raw=nullptr;
    if(FAILED(dialog->GetResult(&item))||FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&raw)))return {};
    std::filesystem::path p(raw);CoTaskMemFree(raw);return p;
}
inline std::filesystem::path selectCacheFolder(HWND hwnd) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IFileOpenDialog> dialog;
    if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog))))return {};
    FILEOPENDIALOGOPTIONS options{};
    if(SUCCEEDED(dialog->GetOptions(&options)))dialog->SetOptions(options|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST|FOS_DONTADDTORECENT|FOS_NOCHANGEDIR);
    dialog->SetTitle(L"选择封面缓存存放位置");
    if(FAILED(dialog->Show(hwnd)))return {};
    ComPtr<IShellItem> item;PWSTR raw=nullptr;
    if(FAILED(dialog->GetResult(&item))||FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&raw)))return {};
    std::filesystem::path p(raw);CoTaskMemFree(raw);return p.lexically_normal();
}
inline std::vector<uint8_t> readFile(const std::filesystem::path& path) {
    if(path.empty())return {};
    const auto e=path.extension().wstring();auto ext=e;for(auto& c:ext)c=std::towlower(c);
    if(ext!=L".png"&&ext!=L".jpg"&&ext!=L".jpeg"&&ext!=L".bmp")return {};
    std::error_code ec;const auto n=std::filesystem::file_size(path,ec);
    if(ec||!n||n>(32u<<20))return {};
    std::ifstream stream(path,std::ios::binary);std::vector<uint8_t> bytes(static_cast<size_t>(n));
    if(!stream.read(reinterpret_cast<char*>(bytes.data()),std::streamsize(n)))return {};
    return bytes;
}
}
