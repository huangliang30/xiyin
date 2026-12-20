#pragma once
#include <windows.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>

namespace music::diag {
// Event must be a compile-time literal and fields must be numbers. Never send
// upstream body, URL, token, user ID, title, search text or error text here.
struct Sink {
    std::mutex mutex;
    std::ofstream stream;
    std::uint64_t written{};
};
inline Sink& sink(){static Sink s;return s;}
inline bool open(const std::filesystem::path& path) noexcept {
    try{auto& s=sink();std::lock_guard guard(s.mutex);s.stream.open(path,std::ios::binary|std::ios::trunc);return bool(s.stream);}
    catch(...){return false;}
}
inline void start() noexcept {
    try{
        wchar_t buf[32768]{};auto n=GetEnvironmentVariableW(L"LOCALAPPDATA",buf,DWORD(std::size(buf)));
        if(!n||n>=std::size(buf))return;
        auto dir=std::filesystem::path(buf)/L"NeteaseMusic"/L"logs";
        std::error_code ec;std::filesystem::create_directories(dir,ec);if(ec)return;
        open(dir/(L"neteasemusic-"+std::to_wstring(GetCurrentProcessId())+L".log"));
    }catch(...){}
}
template<size_t N> void log(const char(&event)[N],std::int64_t a=-1,std::int64_t b=-1,std::int64_t c=-1) noexcept {
    try{
        auto& s=sink();std::lock_guard guard(s.mutex);
        if(!s.stream.is_open()||!s.stream||s.written>=8000)return;
        SYSTEMTIME t{};GetSystemTime(&t);
        s.stream<<std::setfill('0')<<std::setw(4)<<t.wYear<<'-'<<std::setw(2)<<t.wMonth<<'-'<<std::setw(2)<<t.wDay<<'T'
         <<std::setw(2)<<t.wHour<<':'<<std::setw(2)<<t.wMinute<<':'<<std::setw(2)<<t.wSecond<<'.'<<std::setw(3)<<t.wMilliseconds
         <<"Z "<<event;
        if(a!=-1)s.stream<<" a="<<a;if(b!=-1)s.stream<<" b="<<b;if(c!=-1)s.stream<<" c="<<c;
        s.stream<<'\n';s.stream.flush();++s.written;
    }catch(...){}
}
}

