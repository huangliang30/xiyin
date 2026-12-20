#include "netease_qr.hpp"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <stdexcept>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace music::netease {
namespace {

// ---- QR Code encoding (byte mode, ECC L, versions 1..6) ----
// Based on ISO/IEC 18004 tables; only what is needed for short login URLs.

struct VersionInfo {
    int version;
    int totalCodewords;   // data + ecc codewords
    int dataCodewords;    // data codewords for ECC L
    int eccPerBlock;      // ECC L
    int group1Blocks, group1Data, group2Blocks, group2Data;
    int alignmentPos;     // single alignment position (or 0 if none)
};

// ECC L tables for versions 1..6 (total codewords, data codewords, ecc/block, block layout,
// alignment pattern centre for the single bottom-right alignment pattern; 0 = none).
constexpr VersionInfo kVersions[] = {
    {1, 26, 19, 7, 1, 19, 0, 0, 0},   // v1: 21x21, no alignment pattern
    {2, 44, 34, 10, 1, 34, 0, 0, 18}, // v2: 25x25, alignment at (18,18)
    {3, 70, 55, 15, 1, 55, 0, 0, 22}, // v3: 29x29, alignment at (22,22)
    {4, 100, 80, 20, 1, 80, 0, 0, 26}, // v4: 33x33, alignment at (26,26)
    {5, 134, 108, 26, 1, 108, 0, 0, 30}, // v5: 37x37, alignment at (30,30)
    {6, 172, 136, 18, 2, 68, 0, 0, 34}, // v6: 41x41, alignment at (34,34); 136 data, 2x68, 18 ecc
};

constexpr int kMaxVersion = 6;

// GF(256) with polynomial 0x11D.
struct Galois {
    unsigned char exp[512]{};
    unsigned char log[256]{};
    Galois() {
        unsigned x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = (unsigned char)x;
            log[x] = (unsigned char)i;
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        for (int i = 255; i < 512; ++i) exp[i] = exp[i - 255];
    }
    unsigned char mul(unsigned char a, unsigned char b) const {
        if (!a || !b) return 0;
        return exp[log[a] + log[b]];
    }
};

const Galois& gf() { static const Galois g; return g; }

std::vector<unsigned char> rsGenerator(int degree) {
    const auto& G = gf();
    std::vector<unsigned char> poly{1};
    for (int i = 0; i < degree; ++i) {
        std::vector<unsigned char> next(poly.size() + 1, 0);
        unsigned char factor = G.exp[i];
        for (size_t j = 0; j < poly.size(); ++j) {
            next[j] ^= poly[j];
            next[j + 1] ^= G.mul(poly[j], factor);
        }
        poly.swap(next);
    }
    return poly; // coefficients with leading 1
}

std::vector<unsigned char> rsRemainder(const std::vector<unsigned char>& data, int eccLen) {
    const auto& G = gf();
    auto gen = rsGenerator(eccLen);
    std::vector<unsigned char> rem(eccLen, 0);
    for (unsigned char b : data) {
        unsigned char factor = b ^ rem[0];
        for (int i = 0; i < eccLen - 1; ++i) rem[i] = rem[i + 1] ^ G.mul(gen[i + 1], factor);
        rem[eccLen - 1] = G.mul(gen[eccLen], factor);
    }
    return rem;
}

std::vector<unsigned char> encodeData(const std::string& text, const VersionInfo& vi) {
    // Bit stream: mode 0100 (byte), char count (8 bits for versions 1-9), data, terminator, pad.
    std::vector<bool> bits;
    auto pushBits = [&](unsigned value, int count) {
        for (int i = count - 1; i >= 0; --i) bits.push_back((value >> i) & 1 != 0);
    };
    pushBits(0b0100, 4);
    pushBits(unsigned(text.size()), 8);
    for (unsigned char c : text) pushBits(c, 8);
    const int capacityBits = vi.dataCodewords * 8;
    int term = std::min(4, capacityBits - int(bits.size()));
    for (int i = 0; i < term; ++i) bits.push_back(false);
    while (bits.size() % 8) bits.push_back(false);
    std::vector<unsigned char> data;
    for (size_t i = 0; i < bits.size(); i += 8) {
        unsigned b = 0;
        for (int j = 0; j < 8; ++j) b = (b << 1) | (bits[i + j] ? 1 : 0);
        data.push_back((unsigned char)b);
    }
    const unsigned char pads[] = {0xEC, 0x11};
    int pi = 0;
    while (data.size() < size_t(vi.dataCodewords)) data.push_back(pads[pi++ % 2]);
    // Split into blocks and compute ECC, then interleave.
    std::vector<std::vector<unsigned char>> dataBlocks, eccBlocks;
    size_t pos = 0;
    for (int b = 0; b < vi.group1Blocks; ++b) {
        std::vector<unsigned char> blk(data.begin() + pos, data.begin() + pos + vi.group1Data);
        pos += vi.group1Data;
        dataBlocks.push_back(blk);
        eccBlocks.push_back(rsRemainder(blk, vi.eccPerBlock));
    }
    for (int b = 0; b < vi.group2Blocks; ++b) {
        std::vector<unsigned char> blk(data.begin() + pos, data.begin() + pos + vi.group2Data);
        pos += vi.group2Data;
        dataBlocks.push_back(blk);
        eccBlocks.push_back(rsRemainder(blk, vi.eccPerBlock));
    }
    std::vector<unsigned char> out;
    size_t maxData = 0;
    for (auto& blk : dataBlocks) maxData = std::max(maxData, blk.size());
    for (size_t i = 0; i < maxData; ++i)
        for (auto& blk : dataBlocks) if (i < blk.size()) out.push_back(blk[i]);
    for (int i = 0; i < vi.eccPerBlock; ++i)
        for (auto& blk : eccBlocks) if (size_t(i) < blk.size()) out.push_back(blk[i]);
    return out;
}

// Bit placement and masking.
struct Matrix {
    int size = 0;
    std::vector<unsigned char> modules;   // 0/1
    std::vector<unsigned char> reserved;  // 1 = function pattern
    Matrix(int n) : size(n), modules(size_t(n) * n, 0), reserved(size_t(n) * n, 0) {}
    unsigned char& at(int x, int y) { return modules[size_t(y) * size + x]; }
    unsigned char at(int x, int y) const { return modules[size_t(y) * size + x]; }
    unsigned char& res(int x, int y) { return reserved[size_t(y) * size + x]; }
    bool in(int x, int y) const { return x >= 0 && y >= 0 && x < size && y < size; }
};

void setFunction(Matrix& m, int x, int y, bool dark) {
    if (!m.in(x, y)) return;
    m.at(x, y) = dark ? 1 : 0;
    m.res(x, y) = 1;
}

void drawFinder(Matrix& m, int cx, int cy) {
    for (int dy = -4; dy <= 4; ++dy) for (int dx = -4; dx <= 4; ++dx) {
        int x = cx + dx, y = cy + dy;
        if (!m.in(x, y)) continue;
        int d = std::max(std::abs(dx), std::abs(dy));
        bool dark = d != 2 && d != 4;
        setFunction(m, x, y, dark);
    }
}

void drawAlignment(Matrix& m, int cx, int cy) {
    for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) {
        int d = std::max(std::abs(dx), std::abs(dy));
        setFunction(m, cx + dx, cy + dy, d != 1);
    }
}

void drawFormat(Matrix& m, int mask) {
    // ECC L format bits (EC level indicator 01), BCH(15,5) with mask 0x5412.
    int data = (0b01 << 3) | mask;
    int rem = data;
    for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = ((data << 10) | rem) ^ 0x5412;
    auto bit = [&](int i) { return (bits >> i) & 1; };
    // Around top-left finder.
    for (int i = 0; i <= 5; ++i) setFunction(m, 8, i, bit(i));
    setFunction(m, 8, 7, bit(6));
    setFunction(m, 8, 8, bit(7));
    setFunction(m, 7, 8, bit(8));
    for (int i = 9; i < 15; ++i) setFunction(m, 14 - i, 8, bit(i));
    // Around other finders.
    int n = m.size;
    for (int i = 0; i < 8; ++i) setFunction(m, n - 1 - i, 8, bit(i));
    for (int i = 8; i < 15; ++i) setFunction(m, 8, n - 15 + i, bit(i));
    setFunction(m, 8, n - 8, true); // dark module
}

bool maskBit(int mask, int x, int y) {
    switch (mask) {
        case 0: return (x + y) % 2 == 0;
        case 1: return y % 2 == 0;
        case 2: return x % 3 == 0;
        case 3: return (x + y) % 3 == 0;
        case 4: return (x / 3 + y / 2) % 2 == 0;
        case 5: return (x * y) % 2 + (x * y) % 3 == 0;
        case 6: return ((x * y) % 2 + (x * y) % 3) % 2 == 0;
        default: return ((x + y) % 2 + (x * y) % 3) % 2 == 0;
    }
}

// Penalty score (simplified but standard: runs, 2x2 blocks, balance).
int penalty(const Matrix& m) {
    int n = m.size, score = 0;
    // Rule 1: five or more same-color modules in a row/column.
    for (int y = 0; y < n; ++y) {
        int run = 1;
        for (int x = 1; x < n; ++x) {
            if (m.at(x, y) == m.at(x - 1, y)) ++run;
            else { if (run >= 5) score += 3 + (run - 5); run = 1; }
        }
        if (run >= 5) score += 3 + (run - 5);
    }
    for (int x = 0; x < n; ++x) {
        int run = 1;
        for (int y = 1; y < n; ++y) {
            if (m.at(x, y) == m.at(x, y - 1)) ++run;
            else { if (run >= 5) score += 3 + (run - 5); run = 1; }
        }
        if (run >= 5) score += 3 + (run - 5);
    }
    // Rule 2: 2x2 blocks.
    for (int y = 0; y + 1 < n; ++y) for (int x = 0; x + 1 < n; ++x) {
        auto c = m.at(x, y);
        if (c == m.at(x + 1, y) && c == m.at(x, y + 1) && c == m.at(x + 1, y + 1)) score += 3;
    }
    // Rule 3: finder-like pattern 1:1:3:1:1 with 4 lights.
    auto pattern = [&](int x, int y, int dx, int dy) {
        static const int p[7] = {1, 0, 1, 1, 1, 0, 1};
        for (int i = 0; i < 7; ++i) if (m.at(x + dx * i, y + dy * i) != p[i]) return false;
        for (int i = 7; i < 11; ++i) if (m.in(x + dx * i, y + dy * i) && m.at(x + dx * i, y + dy * i)) return false;
        return true;
    };
    for (int y = 0; y < n; ++y) for (int x = 0; x + 10 < n; ++x) {
        if (pattern(x, y, 1, 0)) score += 40;
    }
    for (int x = 0; x < n; ++x) for (int y = 0; y + 10 < n; ++y) {
        if (pattern(x, y, 0, 1)) score += 40;
    }
    // Rule 4: dark ratio deviation.
    int dark = 0;
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) dark += m.at(x, y) != 0;
    int pct = dark * 100 / (n * n);
    score += std::abs(pct - 50) / 5 * 10;
    return score;
}

std::vector<unsigned char> buildMatrix(const std::string& text, int quiet, int* outSize) {
    // Choose smallest version that fits.
    const VersionInfo* vi = nullptr;
    for (const auto& v : kVersions) {
        int bytesNeeded = 2 + int(text.size()); // mode+count (2 bytes) + data
        if (bytesNeeded <= v.dataCodewords) { vi = &v; break; }
    }
    if (!vi) return {};
    auto codewords = encodeData(text, *vi);
    int size = 17 + 4 * vi->version;
    // Build base matrix with function patterns.
    Matrix base(size);
    drawFinder(base, 3, 3);
    drawFinder(base, size - 4, 3);
    drawFinder(base, 3, size - 4);
    // Timing patterns.
    for (int i = 8; i < size - 8; ++i) {
        setFunction(base, 6, i, i % 2 == 0);
        setFunction(base, i, 6, i % 2 == 0);
    }
    if (vi->alignmentPos > 0) drawAlignment(base, vi->alignmentPos, vi->alignmentPos);
    // Reserve format areas.
    drawFormat(base, 0);
    // Place data bits in zigzag columns.
    std::vector<bool> bits;
    for (unsigned char cw : codewords) for (int i = 7; i >= 0; --i) bits.push_back(((cw >> i) & 1) != 0);
    size_t bitIndex = 0;
    int right = size - 1;
    bool upward = true;
    while (right >= 1) {
        if (right == 6) --right; // skip vertical timing column
        for (int i = 0; i < size; ++i) {
            int y = upward ? size - 1 - i : i;
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                if (base.res(x, y)) continue;
                base.at(x, y) = bitIndex < bits.size() && bits[bitIndex] ? 1 : 0;
                ++bitIndex;
            }
        }
        right -= 2;
        upward = !upward;
    }
    // Choose best mask and apply.
    std::optional<Matrix> best;
    int bestScore = 1 << 30;
    int bestMask = 0;
    for (int mask = 0; mask < 8; ++mask) {
        Matrix m = base;
        for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x)
            if (!m.res(x, y) && maskBit(mask, x, y)) m.at(x, y) ^= 1;
        drawFormat(m, mask);
        int score = penalty(m);
        if (score < bestScore) { bestScore = score; best = std::move(m); bestMask = mask; }
    }
    (void)bestMask;
    if (!best) return {};
    // Add quiet zone.
    int full = size + quiet * 2;
    std::vector<unsigned char> out(size_t(full) * full, 0);
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x)
        out[size_t(y + quiet) * full + x + quiet] = best->at(x, y);
    if (outSize) *outSize = full;
    return out;
}

std::vector<unsigned char> pngFromMatrix(const std::vector<unsigned char>& matrix, int size, int imageSize) {
    using Microsoft::WRL::ComPtr;
    if (size <= 0 || matrix.size() != size_t(size) * size) return {};
    int modulesIncludingQuiet = size;
    int scale = std::max(1, imageSize / modulesIncludingQuiet);
    int w = modulesIncludingQuiet * scale;
    std::vector<unsigned char> rgba(size_t(w) * w * 4, 255);
    for (int y = 0; y < w; ++y) for (int x = 0; x < w; ++x) {
        int mx = x / scale, my = y / scale;
        bool dark = matrix[size_t(my) * size + mx] != 0;
        size_t p = (size_t(y) * w + x) * 4;
        rgba[p] = rgba[p + 1] = rgba[p + 2] = dark ? 0 : 255;
        rgba[p + 3] = 255;
    }
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return {};
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return {};
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return {};
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr))) return {};
    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppRGBA;
    if (FAILED(frame->SetSize(UINT(w), UINT(w))) || FAILED(frame->SetPixelFormat(&pixelFormat))) return {};
    if (FAILED(frame->WritePixels(UINT(w), UINT(w * 4), UINT(rgba.size()), rgba.data()))) return {};
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return {};
    STATSTG stat{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))) return {};
    std::vector<unsigned char> png(size_t(stat.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr))) return {};
    ULONG read = 0;
    if (FAILED(stream->Read(png.data(), ULONG(png.size()), &read)) || read != png.size()) return {};
    return png;
}

} // namespace

std::vector<unsigned char> qrMatrix(std::string_view text, int quietZone, int* outSize) {
    if (text.empty()) return {};
    int q = std::clamp(quietZone, 0, 16);
    return buildMatrix(std::string(text), q, outSize);
}

std::vector<unsigned char> qrPng(std::string_view text, int imageSize) {
    int size = 0;
    auto matrix = qrMatrix(text, 4, &size);
    if (matrix.empty() || size <= 0) return {};
    return pngFromMatrix(matrix, size, std::max(64, imageSize));
}

} // namespace music::netease
