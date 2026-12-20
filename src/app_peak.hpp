#pragma once
#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace music {
// Reads only numeric peak values from this process's own render sessions.
// No microphone, endpoint-wide meter, WASAPI capture, or audio buffers.
// Round 4: the worker sleeps on a condition variable when not needed (hidden
// or paused); it only polls at ~30 Hz while the visible UI needs the meter.
class AppPeakMeter {
    using Clock=std::chrono::steady_clock;
    using Meter=Microsoft::WRL::ComPtr<IAudioMeterInformation>;
    bool active_=false, quit_=false;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<float> peak_{0.f};
    std::thread worker_;
    static Meter find(DWORD owner) {
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> enumerator;
        if(FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&enumerator))))return {};
        for(const auto role:{eMultimedia,eConsole}) {
            ComPtr<IMMDevice> device;
            if(FAILED(enumerator->GetDefaultAudioEndpoint(eRender,role,&device)))continue;
            ComPtr<IAudioSessionManager2> manager;
            if(FAILED(device->Activate(__uuidof(IAudioSessionManager2),CLSCTX_INPROC_SERVER,nullptr,reinterpret_cast<void**>(manager.GetAddressOf()))))continue;
            ComPtr<IAudioSessionEnumerator> sessions;int count=0;
            if(FAILED(manager->GetSessionEnumerator(&sessions))||FAILED(sessions->GetCount(&count)))continue;
            count=std::clamp(count,0,512);
            for(int i=0;i<count;++i){
                ComPtr<IAudioSessionControl> value;ComPtr<IAudioSessionControl2> identity;
                if(FAILED(sessions->GetSession(i,&value))||FAILED(value.As(&identity)))continue;
                DWORD pid=0;AudioSessionState state{};
                if(identity->GetProcessId(&pid)!=S_OK||owner!=pid||
                   FAILED(value->GetState(&state))||state!=AudioSessionStateActive)continue;
                Meter meter;if(SUCCEEDED(value.As(&meter)))return meter;
            }
        }
        return {};
    }
    void run() {
        const auto hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        if(SUCCEEDED(hr)) {
            Meter meter;Clock::time_point retry{},expires{};float energy=0;
            for(;;){
                {
                    std::unique_lock lock(mutex_);
                    cv_.wait(lock,[&]{return quit_||active_;});
                    if(quit_)break;
                }
                const auto now=Clock::now();
                float target=0;
                if(now>=retry&&(!meter||now>=expires)){
                    meter=find(GetCurrentProcessId());retry=now+std::chrono::milliseconds(500);expires=now+std::chrono::seconds(3);
                }
                float p=0.f;
                if(meter&&SUCCEEDED(meter->GetPeakValue(&p))&&std::isfinite(p))
                    target=std::sqrt(std::clamp(p,0.f,1.f));
                energy+=(target-energy)*(target>energy?.62f:.19f);
                peak_.store(energy,std::memory_order_relaxed);
                std::unique_lock lock(mutex_);
                if(cv_.wait_for(lock,std::chrono::milliseconds(33),[&]{return quit_||!active_;})){
                    if(quit_)break;
                    // Leaving the visible meter: drop COM state until needed again.
                    meter.Reset();retry={};energy=0;peak_.store(0.f,std::memory_order_relaxed);
                }
            }
        }
        if(SUCCEEDED(hr))CoUninitialize();
    }
public:
    AppPeakMeter():worker_([this]{run();}){}
    ~AppPeakMeter(){
        {std::lock_guard lock(mutex_);quit_=true;}
        cv_.notify_all();
        if(worker_.joinable())worker_.join();
    }
    void active(bool on) {
        {std::lock_guard lock(mutex_);active_=on;}
        cv_.notify_all();
    }
    float peak() const {return peak_.load(std::memory_order_relaxed);}
};
}
