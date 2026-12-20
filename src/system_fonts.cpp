#include "system_fonts.hpp"
#include <windows.h>
#include <dwrite_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>

#pragma comment(lib,"dwrite.lib")

namespace music {
namespace {
using Microsoft::WRL::ComPtr;
using Face=ComPtr<IDWriteFontFaceReference>;
using Bytes=std::span<const unsigned char>;
using std::wstring;
using std::string;
constexpr UINT64 kLimit=64ull*1024*1024;
constexpr UINT32 kMaxLabel=256;

string utf8(const wstring& text) {
    int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text.data(),int(text.size()),nullptr,0,nullptr,nullptr);
    if (n<=0) return {};
    string result(n,'\0');
    if (!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text.data(),int(text.size()),result.data(),n,nullptr,nullptr)) return {};
    return result;
}
wstring identity(std::string_view source) {
    if (source.empty() || source.size()>kMaxLabel*4 || source.find('\0')!=string::npos) return {};
    wchar_t buf[kMaxLabel+1]{};
    auto n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,source.data(),int(source.size()),buf,kMaxLabel);
    if (!n) return {};
    wchar_t folded[2*kMaxLabel+1]{};
    auto count=LCMapStringEx(LOCALE_NAME_INVARIANT,LCMAP_LOWERCASE,buf,n,folded,int(std::size(folded)),nullptr,nullptr,0);
    return count>0?wstring(folded,count):wstring{};
}

// Never depend on the machine's UI locale or a transient DirectWrite index
// for the persisted ID. Keep localized names for filtering and older settings.
SystemFontFamily describe(IDWriteFontFamily& family) {
    ComPtr<IDWriteLocalizedStrings> names;
    if (FAILED(family.GetFamilyNames(&names))) return {};
    SystemFontFamily result;
    int bestZh=0,bestEn=0;
    for (UINT32 i=0,n=std::min<UINT32>(names->GetCount(),256);i<n;++i) {
        wchar_t label[kMaxLabel+1]{},locale[LOCALE_NAME_MAX_LENGTH]{};
        if (FAILED(names->GetString(i,label,UINT32(std::size(label)))) || !*label || label[0]==L'@') continue;
        wstring text(label);
        if (std::any_of(text.begin(),text.end(),[](wchar_t c){return c<32;})) continue;
        auto s=utf8(text);
        if (s.empty()) continue;
        result.aliases.push_back(s);
        if (FAILED(names->GetLocaleName(i,locale,UINT32(std::size(locale))))) continue;
        const int zh=!_wcsicmp(locale,L"zh-CN")?3:
                     (!_wcsnicmp(locale,L"zh-Hans",7) || !_wcsicmp(locale,L"zh-SG"))?2:
                     (!_wcsnicmp(locale,L"zh-",3) || !_wcsicmp(locale,L"zh"))?1:0;
        const int en=!_wcsicmp(locale,L"en-US")?2:
                     (!_wcsnicmp(locale,L"en-",3) || !_wcsicmp(locale,L"en"))?1:0;
        if (zh && (zh>bestZh || (zh==bestZh && s<result.name))) { result.name=s;bestZh=zh; }
        if (en && (en>bestEn || (en==bestEn && s<result.english))) { result.english=s;bestEn=en; }
    }
    auto& aliases=result.aliases;
    if (aliases.empty()) return {};
    std::sort(aliases.begin(),aliases.end());
    aliases.erase(std::unique(aliases.begin(),aliases.end()),aliases.end());
    result.id=result.english.empty()?aliases.front():result.english;
    if (result.name.empty()) result.name=result.id;
    return result;
}

std::uint16_t u16(Bytes b,size_t i) {
    return std::uint16_t((unsigned(b[i])<<8)|b[i+1]);
}
std::uint32_t u32(Bytes b,size_t i) {
    return (std::uint32_t(u16(b,i))<<16)|u16(b,i+2);
}
constexpr std::uint32_t tag(const char (&s)[5]) {
    return (unsigned(s[0])<<24)|(unsigned(s[1])<<16)|(unsigned(s[2])<<8)|unsigned(s[3]);
}

// Only inspect fonts already recognized by the local Windows font system.
// Also require a face and character map that the bundled ImGui stb backend
// understands. DirectWrite itself accepts e.g. CFF2, bitmap and symbol fonts.
bool supportsAtlas(Bytes bytes,UINT32 index) {
    if (bytes.size()<12) return false;
    size_t start=0;
    if (u32(bytes,0)==tag("ttcf")) {
        const auto version=u32(bytes,4), count=u32(bytes,8);
        if ((version!=0x10000 && version!=0x20000) || index>=count || count>(bytes.size()-12)/4) return false;
        start=u32(bytes,12+4*size_t(index));
    } else if (index) return false;
    if (start>bytes.size()-12) return false;
    const auto flavor=u32(bytes,start);
    if (flavor!=0x10000 && flavor!=tag("true") && flavor!=tag("OTTO")) return false;
    size_t count=u16(bytes,start+4);
    if (!count || count>(bytes.size()-start-12)/16) return false;
    Bytes cmap,head,hhea,hmtx,maxp,loca,glyf,cff;
    for (size_t t=0;t<count;++t) {
        auto p=start+12+t*16;
        auto offset=u32(bytes,p+8),length=u32(bytes,p+12);
        if (offset>bytes.size() || length>bytes.size()-offset) return false;
        auto part=bytes.subspan(offset,length);
        switch (u32(bytes,p)) {
        case tag("cmap"): cmap=part; break;
        case tag("head"): head=part; break;
        case tag("hhea"): hhea=part; break;
        case tag("hmtx"): hmtx=part; break;
        case tag("maxp"): maxp=part; break;
        case tag("loca"): loca=part; break;
        case tag("glyf"): glyf=part; break;
        case tag("CFF "): cff=part; break;
        }
    }
    if (cmap.size()<4 || head.size()<54 || hhea.size()<36 || maxp.size()<6) return false;
    const size_t glyphs=u16(maxp,4),metrics=u16(hhea,34),format=u16(head,50);
    if (!glyphs || !metrics || metrics>glyphs || hmtx.size()<2*(metrics+glyphs)) return false;
    if (!glyf.empty()) {
        if (format>1 || loca.size()<(glyphs+1)*(format?4:2)) return false;
    } else if (cff.size()<4 || cff[0]!=1) return false;
    const size_t maps=u16(cmap,2);
    if (maps>(cmap.size()-4)/8) return false;
    size_t selected=0;
    for (size_t i=0;i<maps;++i) {
        auto p=4+i*8;
        auto platform=u16(cmap,p),encoding=u16(cmap,p+2);
        if (!platform || (platform==3 && (encoding==1 || encoding==10)))
            selected=u32(cmap,p+4); // stb chooses the last recognized encoding
    }
    if (!selected || selected>cmap.size()-4) return false;
    auto sub=cmap.subspan(selected);
    auto type=u16(sub,0);
    if (type==12 || type==13)
        return sub.size()>=16 && u32(sub,4)<=sub.size() && u32(sub,12)<=(sub.size()-16)/12;
    if (u16(sub,2)>sub.size()) return false;
    if (!type) return u16(sub,2)>=262;
    if (type==6) return sub.size()>=10 && u16(sub,8)<=(sub.size()-10)/2;
    return type==4 && sub.size()>=16 && u16(sub,6)>0 && u16(sub,6)<=(sub.size()-16)/4;
}

// Data is read strictly through a local font-file reference from DirectWrite.
// The file path is only for rejecting non-local paths and unsupported formats;
// no path supplied by the registry, settings or the caller is ever opened.
bool inspect(const Face& face,SystemFontData* out=nullptr) {
    if (!face || face->GetLocality()!=DWRITE_LOCALITY_LOCAL) return false;
    const auto index=face->GetFontFaceIndex();
    if (index>65535) return false;
    ComPtr<IDWriteFontFile> file;
    ComPtr<IDWriteFontFileLoader> loader;
    ComPtr<IDWriteLocalFontFileLoader> local;
    const void* key=nullptr;
    UINT32 keySize=0,length=0;
    if (FAILED(face->GetFontFile(&file)) || FAILED(file->GetLoader(&loader)) ||
        FAILED(loader.As(&local)) || FAILED(file->GetReferenceKey(&key,&keySize)) ||
        FAILED(local->GetFilePathLengthFromKey(key,keySize,&length)) || length<7 || length>32766) return false;
    wstring path(size_t(length)+1,L'\0');
    if (FAILED(local->GetFilePathFromKey(key,keySize,path.data(),length+1))) return false;
    path.resize(length);
    if (path[1]!=L':' || path[2]!=L'\\' || path.find(L':',2)!=wstring::npos) return false;
    wchar_t root[]={path[0],L':',L'\\',0};
    if (GetDriveTypeW(root)!=DRIVE_FIXED) return false;
    const auto ext=path.c_str()+length-4;
    if (_wcsicmp(ext,L".ttf") && _wcsicmp(ext,L".otf") && _wcsicmp(ext,L".ttc")) return false;
    const auto attr=GetFileAttributesW(path.c_str());
    if (attr==INVALID_FILE_ATTRIBUTES || (attr&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_OFFLINE|
        FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_RECALL_ON_OPEN|FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS))) return false;

    ComPtr<IDWriteFontFileStream> stream;
    UINT64 size=0;
    if (FAILED(local->CreateStreamFromKey(key,keySize,&stream)) || FAILED(stream->GetFileSize(&size)) ||
        size<12 || size>kLimit) return false;
    const void* data=nullptr;
    void* context=nullptr;
    if (FAILED(stream->ReadFileFragment(&data,0,size,&context))) return false;
    struct Release {
        IDWriteFontFileStream* stream;
        void* ctx;
        ~Release() {stream->ReleaseFileFragment(ctx);}
    } guard{stream.Get(),context};
    if (!data) return false;
    Bytes bytes(static_cast<const unsigned char*>(data),size_t(size));
    if (!supportsAtlas(bytes,index)) return false;
    if (out) {
        ComPtr<IDWriteFontFace3> verified;
        if (FAILED(face->CreateFontFace(&verified)) || verified->GetIndex()!=index) return false;
        out->bytes.assign(bytes.begin(),bytes.end());
        out->faceIndex=int(index);
    }
    return true;
}

Face resolve(IDWriteFontFamily& family,bool bold) {
    ComPtr<IDWriteFont> font;
    ComPtr<IDWriteFont3> native;
    Face candidate;
    if (FAILED(family.GetFirstMatchingFont(bold?DWRITE_FONT_WEIGHT_BOLD:DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,DWRITE_FONT_STYLE_NORMAL,&font)) ||
        FAILED(font.As(&native)) || native->GetLocality()!=DWRITE_LOCALITY_LOCAL ||
        FAILED(native->GetFontFaceReference(&candidate))) return {};
    if (bold && (candidate->GetSimulations()&DWRITE_FONT_SIMULATIONS_BOLD)) return {};
    return candidate;
}

struct Entry {
    SystemFontFamily family;
    wstring sortName;
    Face regular;
    ComPtr<IDWriteFontFamily> native;
    std::weak_ptr<SystemFontData> normalCache,boldCache;
};

class Catalog {
public:
    Catalog() {
        ComPtr<IDWriteFactory3> factory;
        ComPtr<IDWriteFontCollection1> collection;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory3),
                reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) ||
            FAILED(factory->GetSystemFontCollection(FALSE,&collection,TRUE))) return;
        for (UINT32 i=0,n=collection->GetFontFamilyCount();i<n;++i) {
            ComPtr<IDWriteFontFamily> family;
            if (FAILED(collection->GetFontFamily(i,&family))) continue;
            auto info=describe(*family.Get());
            if (info.id.empty()) continue;
            auto face=resolve(*family.Get(),false);
            if (!inspect(face)) continue;
            auto key=identity(info.name);
            entries.push_back({std::move(info),std::move(key),std::move(face),std::move(family),{},{}});
        }
        std::sort(entries.begin(),entries.end(),[](const Entry& a,const Entry& b){
            auto result=CompareStringEx(L"zh-CN",SORT_STRINGSORT|NORM_IGNORECASE,
                a.sortName.c_str(),-1,b.sortName.c_str(),-1,nullptr,nullptr,0);
            if (result==CSTR_LESS_THAN || result==CSTR_GREATER_THAN) return result==CSTR_LESS_THAN;
            return a.family.id<b.family.id;
        });
        for (size_t i=0;i<entries.size();++i) {
            const auto& family=entries[i].family;
            auto key=identity(family.id);
            if (!key.empty() && lookup.emplace(std::move(key),i).second) labels.push_back(family);
        }
        // Preserve every canonical lookup even if another font uses a
        // translation of its name as an alias.
        for (size_t i=0;i<entries.size();++i)
            for (const auto& alias:entries[i].family.aliases) {
                auto key=identity(alias);
                if (!key.empty()) lookup.try_emplace(std::move(key),i);
            }
    }

    std::shared_ptr<SystemFontData> load(std::string_view id,bool bold) {
        auto found=lookup.find(identity(id));
        if (found==lookup.end()) return {};
        std::scoped_lock lock(cacheMutex);
        auto& entry=entries[found->second];
        auto& saved=bold?entry.boldCache:entry.normalCache;
        if (auto hit=saved.lock()) return hit;
        auto result=std::make_shared<SystemFontData>();
        if (!bold || !inspect(resolve(*entry.native.Get(),true),result.get())) {
            if (auto normal=entry.normalCache.lock()) result=std::move(normal);
            else if (!inspect(entry.regular,result.get())) return {};
            entry.normalCache=result;
        }
        saved=result;
        return result;
    }
    std::vector<SystemFontFamily> labels;
private:
    std::vector<Entry> entries;
    std::unordered_map<wstring,size_t> lookup;
    std::mutex cacheMutex;
};

Catalog& fonts() {
    static Catalog catalog;
    return catalog;
}
} // namespace

std::vector<SystemFontFamily> enumerateSystemFonts() noexcept {
    try { return fonts().labels; } catch (...) { return {}; }
}
std::shared_ptr<SystemFontData> loadSystemFont(std::string_view id,bool bold) noexcept {
    try { return fonts().load(id,bold); } catch (...) { return {}; }
}
} // namespace music
