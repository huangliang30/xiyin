#include "../src/cover_disk_cache.hpp"
#include <atomic>
#include <cstdio>
#include <fstream>
#include <future>
#include <latch>
#include <stdexcept>
#include <thread>

namespace fs=std::filesystem;
using Cache=music::CoverDiskCache;
using Bytes=Cache::Bytes;
using namespace std::chrono_literals;

namespace {
// Offline only: no URL is ever requested and no user's cache is touched.
struct Scratch {
    fs::path root;
    Scratch() {
        std::uint64_t random=0;
        if (BCryptGenRandom(nullptr,reinterpret_cast<PUCHAR>(&random),sizeof(random),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG)<0) throw std::runtime_error("rng");
        root=fs::temp_directory_path()/("NeteaseMusic-art-test-"+std::to_string(random));
        if (!fs::create_directory(root)) throw std::runtime_error("scratch");
    }
    ~Scratch() {
        std::error_code ec;
        for (fs::directory_iterator it(root,ec),end;!ec && it!=end;it.increment(ec)) {
            auto p=it->path();
            if (p.extension()==".art" || p.extension()==".tmp" || p.filename()=="keep.txt")
                fs::remove(p,ec);
        }
        fs::remove(root,ec);
    }
};
Bytes mockImage(std::uint8_t seed,std::size_t n=128) {
    Bytes b(n,seed);
    b[0]=0xff;b[1]=0xd8;b[2]=0xff;b[n-2]=0xff;b[n-1]=0xd9;
    return b; // compressed container stub, no WIC/GPU needed
}
std::vector<fs::path> files(const fs::path& root) {
    std::vector<fs::path> out;
    for (const auto& entry:fs::directory_iterator(root))
        if (entry.path().extension()==".art") out.push_back(entry.path());
    return out;
}
constexpr auto a="https://y.gtimg.cn/Art.jpg?v=1";
constexpr auto b="https://y.gtimg.cn/Art.jpg?v=2";
constexpr auto c="https://y.gtimg.cn/art.jpg?v=1";
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)

int concurrent() {
    Scratch folder;
    std::atomic<int> calls{};
    auto fetch=[&] {
        ++calls;
        std::this_thread::sleep_for(30ms);
        return mockImage(7);
    };
    {
        Cache cache(folder.root,{});
        std::latch gate(8);
        std::vector<std::future<Bytes>> pending;
        for (int i=0;i<8;++i) {
            pending.push_back(std::async(std::launch::async,[&,i] {
                gate.arrive_and_wait();
                return cache.get(i%2?a:"HTTPS://Y.GTIMG.CN:443/Art.jpg?v=1#player",fetch);
            }));
        }
        for (auto& request:pending) CHECK(request.get()==mockImage(7));
        CHECK(calls==1);
        auto paths=files(folder.root);
        CHECK(paths.size()==1);
        auto name=paths.front().stem().string();
        CHECK(name.size()==64 && name.find_first_not_of("0123456789abcdef")==std::string::npos);
        CHECK(fs::file_size(paths.front())==128);
        std::ifstream in(paths.front(),std::ios::binary);
        Bytes payload(std::istreambuf_iterator<char>(in),{});
        CHECK(payload==mockImage(7));
    }
    Cache reopened(folder.root,{});
    CHECK(reopened.get(a,fetch)==mockImage(7) && calls==1);
    CHECK(reopened.get(b,fetch)==mockImage(7) && reopened.get(c,fetch)==mockImage(7) && calls==3);
    CHECK(files(folder.root).size()==3);
    for (auto url:{"demo:0","account-qr","file:///temp.png","http://x.test/x","https://user@x.test/a"})
        CHECK(reopened.get(url,fetch).empty());
    CHECK(calls==3);
    return 0;
}
int freshness() {
    Scratch folder;
    int calls=0;
    auto fresh=[&]{++calls;return mockImage(4);};
    auto offline=[&]() -> Bytes {++calls;throw std::runtime_error("offline");};
    Cache cache(folder.root,{});
    CHECK(cache.get(a,fresh)==mockImage(4));
    auto path=files(folder.root).at(0);
    auto age=[&](int days) {fs::last_write_time(path,fs::file_time_type::clock::now()-std::chrono::hours(24*days));};
    age(8);
    CHECK(cache.get(a,offline)==mockImage(4) && calls==2);
    CHECK(cache.get(a,offline)==mockImage(4) && calls==2); // shared cooldown
    Cache retry(folder.root,{});
    CHECK(retry.get(a,[&]{++calls;return mockImage(6);})==mockImage(6));
    CHECK(retry.get(a,offline)==mockImage(6) && calls==3);
    age(31);
    CHECK(retry.get(a,offline).empty() && calls==4);
    CHECK(retry.get(a,fresh).empty() && calls==4);
    Cache invalidate(folder.root,{});
    CHECK(invalidate.get(a,fresh)==mockImage(4));
    invalidate.invalidate(a);
    CHECK(!fs::exists(path) && invalidate.get(a,fresh).empty() && calls==5);
    CHECK(invalidate.get(c,[&]{++calls;return Bytes(128,0x1);}).empty());
    CHECK(invalidate.get(c,fresh).empty() && calls==6);
    CHECK(files(folder.root).empty());
    for (const auto& item:fs::directory_iterator(folder.root)) CHECK(item.path().extension()!=".tmp");
    return 0;
}
int eviction() {
    Scratch folder;
    std::ofstream(folder.root/"keep.txt")<<"unrelated";
    int calls=0;
    auto fetch=[&]{++calls;return mockImage(3);};
    Cache::Limits limits;
    limits.entries=2;
    Cache cache(folder.root,limits);
    CHECK(cache.get(a,fetch)==mockImage(3));
    CHECK(cache.get(b,fetch)==mockImage(3));
    std::this_thread::sleep_for(20ms);
    CHECK(cache.get(a,fetch)==mockImage(3));
    CHECK(cache.get(c,fetch)==mockImage(3));
    CHECK(calls==3 && files(folder.root).size()==2);
    CHECK(cache.get(a,fetch)==mockImage(3) && calls==3);
    CHECK(cache.get(b,fetch)==mockImage(3) && calls==4);
    limits.bytes=150;limits.entries=100;
    Cache trimmed(folder.root,limits);
    CHECK(trimmed.get(c,fetch)==mockImage(3));
    CHECK(files(folder.root).size()==1);
    CHECK(trimmed.get(a,[]{return mockImage(8,256);})==mockImage(8,256));
    CHECK(files(folder.root).size()==1 && fs::exists(folder.root/"keep.txt"));
    return 0;
}
int maintenance() {
    Scratch folder;
    std::ofstream(folder.root/"keep.txt")<<"unrelated";
    Cache cache(folder.root,{});
    auto fetch=[] {return mockImage(8);};
    CHECK(cache.get(a,fetch)==mockImage(8));
    CHECK(cache.get(b,fetch)==mockImage(8));
    auto use=cache.usage();
    CHECK(use.available && use.entries==2 && use.bytes==256);
    use=cache.configure(128);
    CHECK(use.available && use.entries==1 && use.bytes==128);
    CHECK(cache.configure(0).entries==1);
    CHECK(cache.get(c,fetch)==mockImage(8) && cache.usage().entries==1);
    CHECK(cache.configure(4096).entries==1);
    std::promise<void> started, release;
    auto ready=release.get_future();
    auto active=std::async(std::launch::async,[&]{return cache.get(c,[&]{
        started.set_value();ready.wait();return mockImage(2);
    });});
    started.get_future().wait();
    const auto cleared=cache.clear();
    release.set_value();
    CHECK(active.get()==mockImage(2));
    CHECK(cleared.available && !cleared.entries && !cleared.bytes && cache.usage().entries==0);
    CHECK(fs::exists(folder.root/"keep.txt"));
    CHECK(cache.get(c,fetch)==mockImage(8) && cache.usage().entries==1);
    return 0;
}
int cooldown() {
    Scratch folder;
    Cache::Limits limits;
    limits.cooldown=100ms;
    Cache cache(folder.root,limits);
    std::atomic<int> calls{};
    std::latch gate(4);
    std::vector<std::future<Bytes>> futures;
    for (int i=0;i<4;++i) {
        futures.push_back(std::async(std::launch::async,[&] {
            gate.arrive_and_wait();
            return cache.get(a,[&]() -> Bytes {
                ++calls;
                std::this_thread::sleep_for(20ms);
                throw std::runtime_error("simulated download failure");
            });
        }));
    }
    for (auto& f:futures) CHECK(f.get().empty());
    CHECK(calls==1);
    auto fetch=[&] {++calls;return mockImage(1);};
    CHECK(cache.get(a,fetch).empty() && calls==1);
    std::this_thread::sleep_for(150ms);
    CHECK(cache.get(a,fetch)==mockImage(1) && calls==2);
    return 0;
}
}
int main() {
    try {
        for (auto test:{concurrent,freshness,eviction,maintenance,cooldown}) {
            if (auto line=test()) {std::printf("cache test failed at line %d\n",line);return 1;}
        }
    } catch (...) {std::puts("cache test setup or I/O failed");return 2;}
    std::puts("cover cache offline fixtures passed");
    return 0;
}
