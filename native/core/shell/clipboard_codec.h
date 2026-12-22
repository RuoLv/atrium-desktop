// WIC image scaling, PNG validation and DIB/DIBV5 <-> PNG codecs for clipboard history.
#pragma once

#include "icon_image.h"

#include <windows.h>
#include <wincodec.h>

#include <cstdint>
#include <vector>

namespace atrium::clipboard {

bool BuildBmpFileFromDib(const uint8_t* dib, size_t dibSize, std::vector<uint8_t>& outBmp);
bool DecodeScaledImage(IWICImagingFactory* wic, const std::vector<uint8_t>& bytes, int maxW, int maxH, IconImage& out, int* srcWOut = nullptr,
                       int* srcHOut = nullptr);
bool InspectPngBytes(IWICImagingFactory* wic, const uint8_t* bytes, size_t size, int& outW, int& outH);
// Any image WIC decodes (BMP, JPEG, PNG...) re-encoded as PNG.
bool EncodeImageToPng(IWICImagingFactory* wic, const uint8_t* bytes, size_t size, std::vector<uint8_t>& outPng, int& outW, int& outH);
bool EncodeDibBytesToPng(IWICImagingFactory* wic, const uint8_t* dib, size_t dibSize, std::vector<uint8_t>& outPng, int& outW, int& outH);
bool DecodePngToDibV5(IWICImagingFactory* wic, const std::vector<uint8_t>& pngBytes, std::vector<uint8_t>& outDibV5);

} // namespace atrium::clipboard
