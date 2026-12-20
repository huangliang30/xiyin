#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace music {

// For background artwork workers only. Cache compressed responses, not RGBA
// textures, so thumbnails and the large player can reuse one original. Neither
// a directory scan nor a network request is performed by the constructor.
class CoverDiskCache {
public:
    using Bytes = std::vector<std::uint8_t>;
    struct Limits {
        std::uintmax_t bytes=128u<<20;
        std::size_t entries=1024;
        std::chrono::milliseconds fresh=std::chrono::hours(24*7);
        std::chrono::milliseconds maxAge=std::chrono::hours(24*30);
        std::chrono::milliseconds cooldown=std::chrono::seconds(30);
    };

    struct Usage {std::uintmax_t bytes=0; std::size_t entries=0; bool available=false;};
    CoverDiskCache()=default;
    explicit CoverDiskCache(std::uintmax_t byteLimit,std::filesystem::path base={})
        : userBase_(std::move(base)) {limits_.bytes=byteLimit;}
    Usage changeDirectory(std::filesystem::path base) {
        std::lock_guard lock(disk_);
        if(!base.empty()&&!safeBase(base))return {};
        if(!base.empty()&&!plainDirectory(base/L"NeteaseMusic-cover-cache"))return {};
        auto previous=userBase_;
        userBase_=std::move(base);
        folder_.clear();files_.clear();bytes_=0;nextScan_={};++generation_;
        auto result=usageLocked();
        if(!result.available){
            userBase_=std::move(previous);folder_.clear();files_.clear();bytes_=0;nextScan_={};
        }
        return result;
    }
    Usage configure(std::uintmax_t bytes) {
        std::lock_guard lock(disk_);
        limits_.bytes=bytes;
        return usageLocked();
    }
    Usage usage() {
        std::lock_guard lock(disk_);
        return usageLocked();
    }
    Usage clear() {
        std::lock_guard lock(disk_);
        ++generation_;
        if(!prepare(true))return {};
        scan(false);
        auto keys=std::vector<std::string>{};
        keys.reserve(files_.size());
        for(auto const& [key,value]:files_)keys.push_back(key);
        for(auto const& key:keys)discard(key);
        return {bytes_,files_.size(),true};
    }
    explicit CoverDiskCache(std::filesystem::path folder, Limits limits)
        : folder_(std::move(folder)), limits_(limits), custom_(true) {}

    // The caller owns the origin allowlist, redirect policy and bounded HTTPS
    // GET. The callback returns compressed image bytes, or {} on failure.
    template<class Fetch>
    Bytes get(std::string_view url,Fetch&& fetch) {
        auto key=digest(url);
        if (key.empty()) return {};
        std::shared_ptr<Flight> work;
        bool cooling=false;
        {
            std::unique_lock lock(gate_);
            if (auto it=active_.find(key);it!=active_.end()) {
                work=it->second;
                work->shared=true;
                work->ready.wait(lock,[&]{return work->done;});
                lock.unlock();
                return work->bytes;
            }
            if (auto it=failures_.find(key);it!=failures_.end()) {
                cooling=it->second.until>Steady::now();
                if (cooling && it->second.invalid) return {};
                if (!cooling) failures_.erase(it);
            }
            work=std::make_shared<Flight>();
            active_.emplace(key,work);
        }

        // Don't hold either lock around fetch(). An unrelated slow cover must
        // not delay cache hits, and any throw must release all waiting tiers.
        Bytes bytes;
        bool fresh=false,failed=false;
        std::uint64_t generation=0;
        try { bytes=read(key,fresh,generation); } catch (...) {}
        if (!fresh && !cooling) {
            Bytes incoming;
            try { incoming=std::forward<Fetch>(fetch)(); } catch (...) {}
            if (image(incoming)) {
                bytes=std::move(incoming);
                try { save(key,bytes,generation); } catch (...) {}
            } else {
                failed=true; // retain a valid stale image on offline failure
            }
        }
        bool shared;
        {
            std::lock_guard lock(gate_);
            if (failed) noteFailure(key,false);
            work->bytes=std::move(bytes);
            work->done=true;
            shared=work->shared;
            active_.erase(key);
        }
        work->ready.notify_all();
        if (!shared) return std::move(work->bytes);
        return work->bytes;
    }

    // Called by a decoder worker if the container was recognizable but WIC
    // rejected the payload. Keep both sizes from immediately refetching it.
    void invalidate(std::string_view url) {
        auto key=digest(url);
        if (key.empty()) return;
        {
            std::lock_guard lock(gate_);
            noteFailure(key,true);
        }
        try {
            std::lock_guard lock(disk_);
            if (prepare()) discard(key);
        } catch (...) {}
    }

private:
    using Path=std::filesystem::path;
    using Steady=std::chrono::steady_clock;
    using FileClock=std::filesystem::file_time_type::clock;
    struct Flight {
        std::condition_variable ready;
        Bytes bytes;
        bool done=false,shared=false;
    };
    struct Failure {Steady::time_point until; bool invalid;};
    struct Entry {std::uintmax_t bytes; std::filesystem::file_time_type used;};
    struct File {
        HANDLE h;
        ~File(){if (h!=INVALID_HANDLE_VALUE) CloseHandle(h);}
        explicit operator bool() const {return h!=INVALID_HANDLE_VALUE;}
    };

    static constexpr std::size_t maxResponse=4u<<20;
    Path folder_,userBase_;
    Limits limits_;
    bool custom_=false;
    std::mutex gate_,disk_;
    std::unordered_map<std::string,std::shared_ptr<Flight>> active_;
    std::unordered_map<std::string,Failure> failures_;
    std::unordered_map<std::string,Entry> files_;
    std::uintmax_t bytes_=0;
    std::uint64_t generation_=0;
    Usage usageLocked(){
        if(!prepare(true))return {};
        scan(limits_.bytes!=0);
        return {bytes_,files_.size(),true};
    }
    Steady::time_point nextScan_{};

    static bool image(const Bytes& b) {
        if (b.size()<12 || b.size()>maxResponse) return false;
        auto prefix=std::string_view(reinterpret_cast<const char*>(b.data()),12);
        return prefix.starts_with("\xff\xd8\xff") || prefix.starts_with("\x89PNG\r\n\x1a\n") ||
               prefix.starts_with("GIF87a") || prefix.starts_with("GIF89a") || prefix.starts_with("BM") ||
               (prefix.starts_with("RIFF") && prefix.substr(8)=="WEBP");
    }
    static std::string hex(const std::array<unsigned char,32>& data) {
        static constexpr char alphabet[]="0123456789abcdef";
        std::string result(64,'0');
        std::size_t i=0;
        for (auto c:data) {result[i++]=alphabet[c>>4];result[i++]=alphabet[c&15];}
        return result;
    }
    static std::string digest(std::string_view url) {
        // Normalize authority only. Preserve path case, escapes, query order
        // and values: two URLs that select different art must not alias.
        if (url.size()<9 || url.size()>8192) return {};
        url=url.substr(0,url.find('#'));
        for (unsigned char c:url) if (c<0x21 || c==0x7f || c=='\\') return {};
        auto split=url.find_first_of("/?",8);
        std::string normalized(url.substr(0,split));
        for (char& c:normalized) if (c>='A' && c<='Z') c=char(c+('a'-'A'));
        if (normalized.ends_with(":443")) normalized.resize(normalized.size()-4);
        if (!normalized.starts_with("https://") || normalized.size()<=8 ||
            normalized.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-",8)!=std::string::npos)
            return {};
        if (split==std::string_view::npos || url[split]=='?') normalized+='/';
        if (split!=std::string_view::npos) normalized+=url.substr(split);
        std::array<unsigned char,32> hash{};
        if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,reinterpret_cast<PUCHAR>(normalized.data()),
                       ULONG(normalized.size()),hash.data(),ULONG(hash.size()))<0) return {};
        return hex(hash);
    }
    void noteFailure(const std::string& key,bool invalid) noexcept {
        try {
            auto now=Steady::now();
            if (failures_.size()>=1024) {
                std::erase_if(failures_,[&](const auto& e){return e.second.until<=now;});
                if (failures_.size()>=1024) failures_.erase(failures_.begin());
            }
            failures_[key]={now+limits_.cooldown,invalid};
        } catch (...) {}
    }

    static bool plainDirectory(const Path& dir) {
        auto a=GetFileAttributesW(dir.c_str());
        if (a==INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(dir.c_str(),nullptr) && GetLastError()!=ERROR_ALREADY_EXISTS) return false;
            a=GetFileAttributesW(dir.c_str());
        }
        return a!=INVALID_FILE_ATTRIBUTES && (a&FILE_ATTRIBUTE_DIRECTORY) && !(a&FILE_ATTRIBUTE_REPARSE_POINT);
    }
    static bool safeBase(const Path& base) {
        const auto path=base.lexically_normal();
        if(!base.is_absolute()||path!=base||base.native().starts_with(L"\\\\")||
           base.root_name().native().size()!=2||GetDriveTypeW(base.root_path().c_str())==DRIVE_REMOTE)return false;
        for(Path p=base;!p.empty();p=p.parent_path()){
            auto attrs=GetFileAttributesW(p.c_str());
            if(attrs==INVALID_FILE_ATTRIBUTES||!(attrs&FILE_ATTRIBUTE_DIRECTORY)||(attrs&FILE_ATTRIBUTE_REPARSE_POINT))return false;
            if(p==p.root_path())break;
        }
        return true;
    }
    // Caller holds disk_. Default path is local and contains no account or URL.
    bool prepare(bool maintenance=false) {
        if(!custom_&&!userBase_.empty()){
            if(!safeBase(userBase_))return false;
            folder_=userBase_/L"NeteaseMusic-cover-cache";
        }else if (folder_.empty() && !custom_) {
            wchar_t local[32768];
            auto n=GetEnvironmentVariableW(L"LOCALAPPDATA",local,DWORD(std::size(local)));
            if (!n || n>=std::size(local)) return false;
            folder_=Path(local)/L"NeteaseMusic"/L"cover-cache-v1";
        }
        if ((!maintenance && (!limits_.entries || !limits_.bytes)) || !folder_.is_absolute() ||
            folder_.native().starts_with(L"\\\\")) return false;
        if (!custom_ && !plainDirectory(folder_.parent_path())) return false;
        if (!plainDirectory(folder_)) return false;
        if (!maintenance && Steady::now()>=nextScan_) scan();
        return true;
    }
    Path path(const std::string& key) const { return folder_/(key+".art"); }
    void forget(const std::string& key) {
        auto it=files_.find(key);
        if (it!=files_.end()) {bytes_-=it->second.bytes;files_.erase(it);}
    }
    bool discard(const std::string& key) {
        if (!DeleteFileW(path(key).c_str()) && GetLastError()!=ERROR_FILE_NOT_FOUND) return false;
        forget(key);
        return true;
    }
    // Reconcile once on first worker use and occasionally for other app
    // instances. Never remove material outside our exact hashed file format.
    void scan(bool shrink=true) {
        std::error_code ec;
        auto previous=std::move(files_);
        files_.clear(); bytes_=0;
        auto now=FileClock::now();
        for (std::filesystem::directory_iterator it(folder_,ec),end; !ec && it!=end; it.increment(ec)) {
            const auto& p=it->path();
            auto filename=p.filename().wstring();
            if (filename.size()!=68 || filename.find_first_not_of(L"0123456789abcdef")!=64 ||
                (!filename.ends_with(L".art") && !filename.ends_with(L".tmp"))) continue;
            auto attrs=GetFileAttributesW(p.c_str());
            if (attrs==INVALID_FILE_ATTRIBUTES || (attrs&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))) continue;
            std::error_code issue;
            auto modified=it->last_write_time(issue);
            if (issue) continue;
            const bool temp=filename.ends_with(L".tmp");
            if (temp && modified>=now-std::chrono::hours(1)) continue;
            auto size=it->file_size(issue);
            if (issue) continue;
            if (temp || !size || size>maxResponse || modified<now-limits_.maxAge) {
                if (DeleteFileW(p.c_str()) || temp) continue;
            }
            std::string key(64,'0');
            for (std::size_t i=0;i<key.size();++i) key[i]=static_cast<char>(filename[i]); // validated ASCII hex
            auto used=modified;
            if (auto old=previous.find(key);old!=previous.end() && old->second.bytes==size)
                used=(std::max)(modified,old->second.used); // in-process LRU survives a rescan, not a restart
            files_.emplace(std::move(key),Entry{size,used});
            bytes_+=size;
        }
        nextScan_=Steady::now()+std::chrono::minutes(5);
        if(shrink)prune();
    }
    void prune() {
        if (files_.size()<=limits_.entries && bytes_<=limits_.bytes) return;
        // Typically just one entry over budget. Avoid copying and sorting
        // all 1,024 digests for every new cover after the cache has filled.
        if (!files_.empty()) {
            auto it=std::min_element(files_.begin(),files_.end(),[](const auto& a,const auto& b){return a.second.used<b.second.used;});
            auto key=it->first;
            discard(key);
            if (files_.size()<=limits_.entries && bytes_<=limits_.bytes) return;
        }
        std::vector<std::pair<std::string,Entry>> oldest(files_.begin(),files_.end());
        std::sort(oldest.begin(),oldest.end(),[](const auto& a,const auto& b){return a.second.used<b.second.used;});
        for (const auto& item:oldest) {
            if (files_.size()<=limits_.entries && bytes_<=limits_.bytes) break;
            discard(item.first);
        }
    }
    Bytes read(const std::string& key,bool& fresh,std::uint64_t& generation) {
        std::lock_guard lock(disk_);
        generation=generation_;
        if (!prepare()) return {};
        auto file=path(key);
        File handle{CreateFileW(file.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,
                                OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr)};
        if (!handle) {if (GetLastError()==ERROR_FILE_NOT_FOUND) forget(key);return {};}
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle.h,&info) || (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) ||
            info.nNumberOfLinks!=1 || info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow>maxResponse) return {};
        std::error_code ec;
        auto modified=std::filesystem::last_write_time(file,ec);
        auto now=FileClock::now();
        if (ec || modified>now+std::chrono::minutes(5) || modified<now-limits_.maxAge) return {};
        Bytes b(info.nFileSizeLow);
        DWORD got=0;
        if (!ReadFile(handle.h,b.data(),DWORD(b.size()),&got,nullptr) || got!=b.size() || !image(b)) return {};
        // In-memory recency for pruning is distinct from freshness on disk.
        // Hits never extend the seven-day network revalidation interval.
        if (auto it=files_.find(key);it!=files_.end()) it->second.used=now;
        fresh=modified>=now-limits_.fresh;
        return b;
    }
    void save(const std::string& key,const Bytes& data,std::uint64_t generation) {
        std::lock_guard lock(disk_);
        if(generation!=generation_||data.size()>limits_.bytes||!prepare())return;
        std::array<unsigned char,32> rand{};
        if (BCryptGenRandom(nullptr,rand.data(),ULONG(rand.size()),BCRYPT_USE_SYSTEM_PREFERRED_RNG)<0) return;
        auto temp=folder_/(hex(rand)+".tmp"), final=path(key);
        bool ok=false;
        {
            File handle{CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr)};
            if (!handle) return;
            DWORD written=0;
            ok=WriteFile(handle.h,data.data(),DWORD(data.size()),&written,nullptr) && written==data.size();
        }
        if (!ok || !MoveFileExW(temp.c_str(),final.c_str(),MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(temp.c_str());
            return;
        }
        forget(key);
        files_.emplace(key,Entry{data.size(),FileClock::now()});
        bytes_+=data.size();
        prune();
    }
};
} // namespace music
