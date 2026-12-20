#include <windows.h>
#include <objbase.h>
#include "local_music.hpp"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;
using namespace music;

namespace {
void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}
struct TempDir {
    fs::path dir;
    TempDir() {
        dir = fs::temp_directory_path() / (L"xiyin-local-test-" +
            std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir / L"sub");
    }
    ~TempDir() { std::error_code ec; fs::remove_all(dir, ec); }
};
void writeWav(const fs::path& path, std::uint32_t sampleBytes) {
    std::ofstream file(path, std::ios::binary);
    auto u32 = [&](std::uint32_t n, unsigned bytes = 4) {
        for (unsigned b = 0; b < bytes; ++b) file.put(static_cast<char>(n >> (8 * b)));
    };
    file << "RIFF"; u32(36 + sampleBytes); file << "WAVEfmt "; u32(16);
    u32(1, 2); u32(1, 2); u32(8000); u32(16000); u32(2, 2); u32(16, 2);
    file << "data"; u32(sampleBytes);
    for (std::uint32_t i = 0; i < sampleBytes; ++i) file.put(0);
}
} // namespace

int main() try {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct ComGuard { HRESULT hr; ~ComGuard() { if (SUCCEEDED(hr)) CoUninitialize(); } } comGuard{com};
    TempDir tmp;
    const fs::path wav = tmp.dir / L"First Song.wav";
    const fs::path flac = tmp.dir / L"sub" / L"Second.flac";
    const fs::path txt = tmp.dir / L"notes.txt";
    writeWav(wav, 8000); // 0.5 s, 8 kHz mono 16-bit
    { std::ofstream f(flac, std::ios::binary); f << "fLaC"; }
    { std::ofstream f(txt); f << "not audio"; }

    require(localmusic::isAudioPath(L"A.MP3"), "uppercase extension not recognised");
    require(localmusic::isAudioPath(L"song.flac"), "flac extension not recognised");
    require(!localmusic::isAudioPath(txt.wstring()), "text file treated as audio");

    const auto id1 = localmusic::makeId(wav.wstring());
    require(id1 == localmusic::makeId(wav.wstring()), "id is not stable");
    require(id1.starts_with("local:"), "id prefix missing");

    const Track t = localmusic::readTrack(wav.wstring());
    require(t.id == id1, "readTrack id mismatch");
    require(t.localPath == fs::path(wav).string(), "localPath not recorded");
    require(t.cover == "local:" + t.localPath, "cover key missing local prefix");
    require(!t.title.empty(), "title fallback missing");
    require(t.duration >= 0 && t.duration <= 24 * 3600, "duration out of range");

    const auto files = localmusic::scanFiles({wav.wstring(), txt.wstring()});
    require(files.size() == 1 && files[0].localPath == t.localPath, "scanFiles filter failed");
    require(localmusic::scanFiles({txt.wstring()}).empty(), "scanFiles accepted non-audio");

    const auto folder = localmusic::scanFolder(tmp.dir.wstring());
    require(folder.size() == 2, "scanFolder should find both audio files");
    require(localmusic::scanFolder(tmp.dir.wstring(), 1).size() == 1, "scanFolder maxTracks ignored");

    // Same-name .lrc sidecar with UTF-8 BOM.
    { fs::path lrcPath = wav; lrcPath.replace_extension(L".lrc");
      std::ofstream f(lrcPath, std::ios::binary);
      f << "\xEF\xBB\xBF[00:01.00]你好，本地音乐\n"; }
    std::string lyric;
    require(localmusic::readSidecarLyric(t.localPath, lyric), "sidecar lyric not found");
    require(lyric.find("你好") != std::string::npos && lyric.find("\xEF\xBB\xBF") == std::string::npos,
            "sidecar lyric not decoded/BOM not stripped");
    require(!localmusic::readSidecarLyric(fs::path(txt).string(), lyric), "unexpected lyric for text file");

    // Index round-trip.
    const fs::path index = tmp.dir / L"local-library-v1.txt";
    std::vector<Track> out;
    require(localmusic::saveIndex(index.wstring(), {t}), "saveIndex failed");
    require(localmusic::loadIndex(index.wstring(), out), "loadIndex failed");
    require(out.size() == 1, "index size mismatch");
    require(out[0].id == t.id && out[0].localPath == t.localPath && out[0].title == t.title &&
            out[0].artist == t.artist && out[0].album == t.album && out[0].cover == t.cover &&
            out[0].duration == t.duration, "index round-trip mismatch");
    require(!localmusic::loadIndex((tmp.dir / L"missing.txt").wstring(), out) && out.empty(),
            "missing index should be empty");

    // Thumbnail is best-effort (Shell handlers vary); verify shape if produced.
    const auto image = localmusic::thumbnail(wav.wstring(), 96);
    if (image.w && image.h)
        require(image.rgba.size() == size_t(image.w) * image.h * 4, "thumbnail buffer size mismatch");

    std::cout << "local_music: ok\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "local_music test failed: " << e.what() << "\n";
    return 1;
}
