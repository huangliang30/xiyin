#include "audio.hpp"
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

using namespace std::chrono_literals;
using music::AudioState;
using music::AudioStatus;

namespace {
void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}
struct Fixture {
    std::filesystem::path name;
    Fixture() {
        name = std::filesystem::temp_directory_path() /
            (L"NeteaseMusic-audio-" + std::to_wstring(
                std::chrono::steady_clock::now().time_since_epoch().count()) + L"-音乐.wav");
        std::ofstream file(name, std::ios::binary);
        auto write = [&](std::uint32_t n, unsigned bytes = 4) {
            for (unsigned b = 0; b < bytes; ++b) file.put(static_cast<char>(n >> (8 * b)));
        };
        constexpr auto bytes = 48000 * 2 * 4;
        file << "RIFF"; write(36 + bytes); file << "WAVEfmt "; write(16);
        write(1, 2); write(1, 2); write(48000); write(96000); write(2, 2); write(16, 2);
        file << "data"; write(bytes);
        for (auto i = 0; i < bytes; ++i) file.put(0); // never play an audible test tone
        require(file.good(), "cannot generate WAV fixture");
    }
    ~Fixture() { std::error_code error; std::filesystem::remove(name, error); }
};
}

int main(int argc, char** argv) try {
    Fixture fixture;
    const auto bytes = fixture.name.u8string();
    const std::string source = argc > 1 ? argv[1] :
        std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    music::AudioPlayer p;
    auto waitFor = [&](const char* label, auto predicate) {
        auto until = std::chrono::steady_clock::now() + 5s;
        for (;;) {
            AudioStatus s = p.status();
            if (predicate(s)) {
                std::cout << label << ": state=" << static_cast<int>(s.state)
                          << " pos=" << s.position << "/" << s.duration
                          << " seek=" << s.seekable << " generation=" << s.generation << std::endl;
                return s;
            }
            if (s.state == AudioState::Error || std::chrono::steady_clock::now() > until) {
                std::cerr << label << ": state=" << static_cast<int>(s.state)
                          << " pos=" << s.position << "/" << s.duration
                          << " seek=" << s.seekable << " " << s.error << std::endl;
                throw std::runtime_error(label);
            }
            std::this_thread::sleep_for(10ms);
        }
    };
    p.setVolume(-1.f);
    require(p.status().volume == 0.f, "volume not clamped");
    p.open("");
    waitFor("empty source", [](auto& s) { return s.state == AudioState::Error && !s.error.empty(); });
    for (int i = 0; i < 8; ++i) {
        p.open("missing-caesar-fixture.wav");
        std::this_thread::sleep_for(1ms);
        p.open(source);
    }
    auto id = p.open(source, false);
    waitFor("paused load", [&](auto& s) {
        return s.generation == id && s.state == AudioState::Paused && s.seekable &&
            std::abs(s.duration - 4) < 0.25;
    });
    p.play();
    waitFor("play", [](auto& s) { return s.state == AudioState::Playing && s.position > .15; });
    p.pause();
    auto paused = waitFor("pause", [](auto& s) { return s.state == AudioState::Paused; });
    std::this_thread::sleep_for(200ms);
    require(std::abs(p.status().position - paused.position) < .08, "position advanced while paused");
    p.seek(2.0);
    waitFor("seek paused", [](auto& s) { return s.state == AudioState::Paused && std::abs(s.position - 2.0) < .12; });
    p.play();
    waitFor("resume", [](auto& s) { return s.state == AudioState::Playing && s.position > 2.1; });
    p.seek(3.4);
    waitFor("ended", [](auto& s) { return s.state == AudioState::Ended; });
    p.play();
    waitFor("replay", [](auto& s) { return s.state == AudioState::Playing && s.position > .08 && s.position < 1; });
    p.stop();
    std::this_thread::sleep_for(150ms);
    require(p.status().state == AudioState::Idle && p.status().generation > id, "stop failed");
    p.open(source);
    p.seek(1.5);
    waitFor("early seek", [](auto& s) { return s.state == AudioState::Playing && s.position >= 1.45; });
    id = p.open(source, true, 0, 0, 1.8);
    waitFor("atomic restore seek", [&](auto& s) {
        return s.generation == id && s.state == AudioState::Playing && s.position >= 1.75;
    });
    p.open("missing-caesar-fixture.wav");
    auto failed = waitFor("bad source", [](auto& s) { return s.state == AudioState::Error; });
    require(failed.error.find("missing-caesar") == std::string::npos, "source in error");
    // Verify volume against the actual MF engine, not just UI preferences.
    // All samples remain silent and no system mixer settings are changed.
    p.setVolume(.5f);
    p.setPlaybackFade(true);
    p.setVolumeBalance(2);
    id = p.open(source,true,-10.0,.90);
    const double expected = .5*std::pow(10.0,-6.0/20);
    waitFor("balanced", [&](auto& s) {
        return s.generation == id && s.state == AudioState::Playing &&
            s.volume == .5f && std::abs(s.outputVolume-expected) < .001;
    });
    p.pause();
    waitFor("partial fade", [&](auto& s) {
        return s.fadingOut && s.outputVolume > .01 && s.outputVolume < expected*.85;
    });
    p.play();
    waitFor("reversed fade", [&](auto& s) {
        return !s.fadingOut && s.state == AudioState::Playing && std::abs(s.outputVolume-expected) < .001;
    });
    p.setVolumeBalance(0);
    waitFor("balance off", [](auto& s) { return std::abs(s.outputVolume-.5) < .001; });
    p.pause();
    waitFor("fading", [](auto& s) { return s.fadingOut; });
    p.setVolumeBalance(1);
    waitFor("fade done", [](auto& s) { return s.state == AudioState::Paused && !s.fadingOut && s.outputVolume == 0; });
    p.play();
    waitFor("resume ramp", [](auto& s) { return s.outputVolume > .01 && s.outputVolume < .15; });
    p.setPlaybackFade(false);
    waitFor("disable fade", [](auto& s) { return std::abs(s.outputVolume-.5*std::pow(10.0,-9.0/20)) < .001; });
    p.pause();
    waitFor("instant pause", [](auto& s) { return s.state == AudioState::Paused && !s.fadingOut; });
    p.setVolumeBalance(3);
    id = p.open(source,true,3,.8);
    waitFor("peak protection", [&](auto& s) {
        return s.generation == id && s.state == AudioState::Playing && std::abs(s.outputVolume-.625) < .001;
    });
    p.setPlaybackFade(true);
    p.pause();
    waitFor("preempted fade", [](auto& s) { return s.fadingOut; });
    id = p.open(source);
    waitFor("unmeasured", [&](auto& s) {
        return s.generation == id && s.state == AudioState::Playing && !s.fadingOut &&
            s.position > .8 && std::abs(s.outputVolume-.5) < .001;
    });
    p.stop();
    std::cout << "audio tests passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "audio test failed: " << e.what() << '\n';
    return 1;
}
