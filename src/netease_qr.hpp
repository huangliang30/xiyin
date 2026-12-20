#pragma once
// Minimal QR Code (Model 2, byte mode, ECC level L, versions 1-6) + PNG encoding via WIC.
#include <cstdint>
#include <string>
#include <vector>

namespace music::netease {

// Returns PNG bytes of a QR code for `text`, or empty on failure.
// `imageSize` is the approximate pixel size (the module scale is rounded down to fit).
std::vector<unsigned char> qrPng(std::string_view text, int imageSize = 240);

// Exposes the module matrix (row-major, 1 = dark) for fixture tests; empty if text too long.
// `outSize` receives the matrix dimension (including quiet zone).
std::vector<unsigned char> qrMatrix(std::string_view text, int quietZone = 4, int* outSize = nullptr);

} // namespace music::netease
