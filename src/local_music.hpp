#pragma once
// 本地音乐：用户主动选择的文件/目录扫描、Windows Shell 属性元数据、缩略图封面、
// 同名 .lrc 歌词与轻量本地曲库索引。不扫描全盘、不建数据库、不常驻后台。
#include "music_provider.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace music::localmusic {

struct Image {
    unsigned w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
};

inline constexpr std::size_t MaxTracks = 5000;

// 稳定本地 ID：local:<path FNV-1a 64 hex>。
std::string makeId(const std::wstring& path);
bool isAudioPath(const std::wstring& path);

// 读取单个文件的 Shell 属性（Title/Artist/Album/Duration）；缺失时回退文件名。
Track readTrack(const std::wstring& path);
std::vector<Track> scanFiles(std::vector<std::wstring> files, std::size_t maxTracks = MaxTracks,
                             const std::atomic_bool* cancel = nullptr);
std::vector<Track> scanFolder(const std::wstring& folder, std::size_t maxTracks = MaxTracks,
                              const std::atomic_bool* cancel = nullptr);

// 通过 Shell 缩略图/内嵌封面生成 <=side 的 RGBA 图（失败返回空，由 Covers 用占位封面）。
Image thumbnail(const std::wstring& path, unsigned side);

// 读取与音频同名的 .lrc（UTF-8 / 带 BOM 均可）。
bool readSidecarLyric(const std::string& utf8Path, std::string& out);

// UI 线程文件/文件夹选择（owner 传 HWND；无选择返回空）。
std::vector<std::wstring> pickAudioFiles(void* owner);
std::wstring pickFolder(void* owner);

// 本地曲库索引（%LOCALAPPDATA%\NeteaseMusic\local-library-v1.txt）。
bool loadIndex(const std::wstring& file, std::vector<Track>& tracks);
bool saveIndex(const std::wstring& file, const std::vector<Track>& tracks);

} // namespace music::localmusic
