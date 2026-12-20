#include "local_music.hpp"
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <propsys.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <system_error>
#include <utility>

namespace music::localmusic {
namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

std::string toUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring toWide(std::string_view text) {
    if (text.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n);
    return out;
}

std::string lowerExtension(const std::wstring& path) {
    std::wstring ext = fs::path(path).extension().wstring();
    for (auto& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = wchar_t(ch + (L'a' - L'A'));
    }
    return toUtf8(ext);
}

// Windows Shell 属性: string / multi-string vector.
std::string propertyString(IPropertyStore* store, REFPROPERTYKEY key) {
    PROPVARIANT pv; PropVariantInit(&pv);
    std::string out;
    if (store && SUCCEEDED(store->GetValue(key, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
            out = toUtf8(pv.pwszVal);
        } else if (pv.vt == (VT_VECTOR | VT_LPWSTR) && pv.calpwstr.cElems > 0 && pv.calpwstr.pElems) {
            for (ULONG i = 0; i < pv.calpwstr.cElems; ++i) {
                if (!pv.calpwstr.pElems[i] || !pv.calpwstr.pElems[i][0]) continue;
                if (!out.empty()) out += " / ";
                out += toUtf8(pv.calpwstr.pElems[i]);
            }
        }
    }
    PropVariantClear(&pv);
    return out;
}

int propertyDuration(IPropertyStore* store) {
    PROPVARIANT pv; PropVariantInit(&pv);
    int seconds = 0;
    if (store && SUCCEEDED(store->GetValue(PKEY_Media_Duration, &pv))) {
        if (pv.vt == VT_UI8) seconds = int(pv.uhVal.QuadPart / 10000000ULL);
        else if (pv.vt == VT_I8) seconds = int(pv.hVal.QuadPart / 10000000LL);
        else if (pv.vt == VT_UI4) seconds = int(pv.ulVal / 1000);
    }
    PropVariantClear(&pv);
    return std::clamp(seconds, 0, 24 * 3600);
}

bool skipDirectory(const fs::path& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return true;
    return (attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_REPARSE_POINT)) != 0;
}

Image fromBitmap(HBITMAP hbmp) {
    if (!hbmp) return {};
    BITMAP bm{};
    if (!GetObjectW(hbmp, sizeof(bm), &bm)) { DeleteObject(hbmp); return {}; }
    const int w = bm.bmWidth, h = bm.bmHeight;
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) { DeleteObject(hbmp); return {}; }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h; // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    std::vector<std::uint8_t> pixels(size_t(w) * size_t(h) * 4);
    HDC dc = GetDC(nullptr);
    if (!dc) { DeleteObject(hbmp); return {}; }
    const int rows = GetDIBits(dc, hbmp, 0, UINT(h), pixels.data(), &info, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    DeleteObject(hbmp);
    if (rows <= 0) return {};
    bool anyAlpha = false;
    for (size_t i = 3; i < pixels.size(); i += 4) {
        if (pixels[i]) { anyAlpha = true; break; }
    }
    for (size_t i = 0; i < pixels.size(); i += 4) {
        const std::uint8_t b = pixels[i], g = pixels[i + 1], r = pixels[i + 2], a = pixels[i + 3];
        pixels[i] = r; pixels[i + 1] = g; pixels[i + 2] = b; pixels[i + 3] = anyAlpha ? a : 255;
    }
    return Image{unsigned(w), unsigned(h), std::move(pixels)};
}
} // namespace

bool isAudioPath(const std::wstring& path) {
    static constexpr const char* extensions[] = {
        ".mp3", ".flac", ".wav", ".m4a", ".aac", ".ogg", ".wma", ".opus"
    };
    const auto ext = lowerExtension(path);
    return std::any_of(std::begin(extensions), std::end(extensions),
                       [&](const char* e) { return ext == e; });
}

std::string makeId(const std::wstring& path) {
    const auto bytes = toUtf8(path);
    std::uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : bytes) { hash ^= c; hash *= 1099511628211ULL; }
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "local:%016llx", static_cast<unsigned long long>(hash));
    return buf;
}

Track readTrack(const std::wstring& path) {
    Track t;
    t.localPath = toUtf8(path);
    t.id = makeId(path);
    t.cover = std::string("local:") + t.localPath;
    t.title = toUtf8(fs::path(path).stem().wstring());
    if (t.title.empty()) t.title = toUtf8(fs::path(path).filename().wstring());
    ComPtr<IPropertyStore> store;
    if (SUCCEEDED(SHGetPropertyStoreFromParsingName(path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store))) && store) {
        const auto title = propertyString(store.Get(), PKEY_Title);
        if (!title.empty()) t.title = title;
        t.artist = propertyString(store.Get(), PKEY_Music_Artist);
        t.album = propertyString(store.Get(), PKEY_Music_AlbumTitle);
        t.duration = propertyDuration(store.Get());
    }
    return t;
}

std::vector<Track> scanFiles(std::vector<std::wstring> files, std::size_t maxTracks,
                             const std::atomic_bool* cancel) {
    std::vector<Track> out;
    for (auto& path : files) {
        if (out.size() >= maxTracks) break;
        if (cancel && cancel->load(std::memory_order_relaxed)) break;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec) || !isAudioPath(path)) continue;
        out.push_back(readTrack(path));
    }
    return out;
}

std::vector<Track> scanFolder(const std::wstring& folder, std::size_t maxTracks,
                              const std::atomic_bool* cancel) {
    std::vector<Track> out;
    std::error_code ec;
    if (folder.empty() || !fs::is_directory(folder, ec)) return out;
    fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
    std::size_t visited = 0;
    for (; !ec && it != end && out.size() < maxTracks; it.increment(ec)) {
        if (cancel && cancel->load(std::memory_order_relaxed)) break;
        if (++visited > 200000) break;
        const auto& entry = *it;
        std::error_code entryEc;
        if (entry.is_symlink(entryEc)) { if (entry.is_directory(entryEc)) it.disable_recursion_pending(); continue; }
        if (entry.is_directory(entryEc)) {
            if (skipDirectory(entry.path())) it.disable_recursion_pending();
            continue;
        }
        if (!entry.is_regular_file(entryEc)) continue;
        const auto path = entry.path().wstring();
        if (!isAudioPath(path)) continue;
        out.push_back(readTrack(path));
    }
    return out;
}

Image thumbnail(const std::wstring& path, unsigned side) {
    if (path.empty() || side == 0) return {};
    side = std::clamp(side, 16u, 1024u);
    ComPtr<IShellItem> item;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) return {};
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(item.As(&factory))) return {};
    HBITMAP hbmp = nullptr;
    const SIZE size{LONG(side), LONG(side)};
    HRESULT hr = factory->GetImage(size, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
    if (FAILED(hr) || !hbmp) hr = factory->GetImage(size, SIIGBF_BIGGERSIZEOK, &hbmp);
    if (FAILED(hr) || !hbmp) return {};
    return fromBitmap(hbmp);
}

bool readSidecarLyric(const std::string& utf8Path, std::string& out) {
    out.clear();
    if (utf8Path.empty()) return false;
    fs::path lrc = fs::path(toWide(utf8Path));
    lrc.replace_extension(L".lrc");
    std::error_code ec;
    if (!fs::is_regular_file(lrc, ec)) return false;
    std::ifstream in(lrc, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size <= 0 || size > (256u << 10)) return false;
    in.seekg(0, std::ios::beg);
    std::string text(size_t(size), '\0');
    in.read(text.data(), std::streamsize(text.size()));
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
        text.erase(0, 3);
    if (text.empty()) return false;
    out = std::move(text);
    return true;
}

std::vector<std::wstring> pickAudioFiles(void* owner) {
    std::vector<std::wstring> result;
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog)))) return result;
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
        dialog->SetOptions(options | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    const COMDLG_FILTERSPEC filters[] = {
        {L"音频文件", L"*.mp3;*.flac;*.wav;*.m4a;*.aac;*.ogg;*.wma;*.opus"},
        {L"所有文件", L"*.*"},
    };
    dialog->SetFileTypes(2, filters);
    dialog->SetFileTypeIndex(1);
    dialog->SetTitle(L"导入本地音乐");
    if (FAILED(dialog->Show(static_cast<HWND>(owner)))) return result;
    ComPtr<IShellItemArray> items;
    if (FAILED(dialog->GetResults(&items))) return result;
    DWORD count = 0;
    items->GetCount(&count);
    result.reserve(count);
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        if (FAILED(items->GetItemAt(i, &item))) continue;
        PWSTR name = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) && name) {
            result.emplace_back(name);
            CoTaskMemFree(name);
        }
    }
    return result;
}

std::wstring pickFolder(void* owner) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog)))) return {};
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dialog->SetTitle(L"选择本地音乐文件夹");
    if (FAILED(dialog->Show(static_cast<HWND>(owner)))) return {};
    ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item))) return {};
    PWSTR name = nullptr;
    std::wstring result;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) && name) {
        result = name;
        CoTaskMemFree(name);
    }
    return result;
}

bool loadIndex(const std::wstring& file, std::vector<Track>& tracks) {
    tracks.clear();
    if (file.empty()) return false;
    std::ifstream in(fs::path(file), std::ios::binary);
    if (!in) return false;
    int version = 0;
    std::size_t count = 0;
    if (!(in >> version >> count) || version != 1 || count > MaxTracks) return false;
    tracks.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        Track t;
        if (!(in >> std::quoted(t.id) >> std::quoted(t.title) >> std::quoted(t.artist) >>
              std::quoted(t.album) >> std::quoted(t.cover) >> t.duration >> std::quoted(t.localPath))) break;
        if (t.localPath.empty()) continue;
        const auto widePath = toWide(t.localPath);
        if (t.id.empty()) t.id = makeId(widePath);
        if (t.cover.empty()) t.cover = std::string("local:") + t.localPath;
        tracks.push_back(std::move(t));
    }
    return !tracks.empty();
}

bool saveIndex(const std::wstring& file, const std::vector<Track>& tracks) {
    if (file.empty()) return false;
    std::error_code ec;
    fs::create_directories(fs::path(file).parent_path(), ec);
    fs::path temp = fs::path(file);
    temp += L".tmp";
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    const std::size_t count = std::min(tracks.size(), MaxTracks);
    out << 1 << ' ' << count << '\n';
    for (std::size_t i = 0; i < count; ++i) {
        const auto& t = tracks[i];
        if (t.localPath.empty()) continue;
        out << std::quoted(t.id) << ' ' << std::quoted(t.title) << ' ' << std::quoted(t.artist) << ' '
            << std::quoted(t.album) << ' ' << std::quoted(t.cover) << ' ' << t.duration << ' '
            << std::quoted(t.localPath) << '\n';
    }
    out.close();
    if (!out) return false;
    return MoveFileExW(temp.c_str(), file.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

} // namespace music::localmusic
