// Generate reproducible 24-bit input for the production clipboard codec.
#pragma once

#include "shell/clipboard_codec.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace atrium::test {

inline std::vector<uint8_t> MakePng(IWICImagingFactory* wic, int width, int height, uint8_t seed)
{
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(header);
    header.biWidth = width;
    header.biHeight = height;
    header.biPlanes = 1;
    header.biBitCount = 24;
    const size_t stride = (static_cast<size_t>(width) * 3 + 3) & ~size_t{3};
    std::vector<uint8_t> dib(sizeof(header) + stride * static_cast<size_t>(height));
    std::memcpy(dib.data(), &header, sizeof(header));
    for (size_t i = sizeof(header); i < dib.size(); ++i)
        dib[i] = static_cast<uint8_t>(seed + i);
    std::vector<uint8_t> png;
    int w = 0, h = 0;
    if (!clipboard::EncodeDibBytesToPng(wic, dib.data(), dib.size(), png, w, h) || w != width || h != height)
        return {};
    return png;
}

} // namespace atrium::test
