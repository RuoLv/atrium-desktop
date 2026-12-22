// WIC image scaling, PNG validation and DIB/DIBV5 <-> PNG codecs for clipboard history.
#include "shell/clipboard_codec.h"

#include "shell/clipboard_history.h"
#include "shell/clipboard_store.h"

#include <objbase.h>
#include <winrt/base.h>

#include <algorithm>
#include <cstring>
#include <limits>

namespace atrium::clipboard {

namespace {

constexpr uint32_t kMaxImageDim = 16384;

bool ReadStreamBytes(IStream* stream, std::vector<uint8_t>& out)
{
    out.clear();
    if (!stream)
        return false;
    STATSTG st{};
    if (FAILED(stream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0 || st.cbSize.QuadPart > kMaxImageBytes)
        return false;
    const LARGE_INTEGER zero{};
    if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr)))
        return false;
    out.resize(static_cast<size_t>(st.cbSize.QuadPart));
    ULONG read = 0;
    if (FAILED(stream->Read(out.data(), static_cast<ULONG>(out.size()), &read)) || read != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

bool HasAlphaFormat(const WICPixelFormatGUID& fmt)
{
    return fmt == GUID_WICPixelFormat32bppBGRA || fmt == GUID_WICPixelFormat32bppPBGRA || fmt == GUID_WICPixelFormat32bppRGBA ||
           fmt == GUID_WICPixelFormat32bppPRGBA;
}

} // namespace

bool BuildBmpFileFromDib(const uint8_t* dib, size_t dibSize, std::vector<uint8_t>& outBmp)
{
    outBmp.clear();
    if (!dib || dibSize < sizeof(BITMAPCOREHEADER))
        return false;
    uint32_t headerSize = 0;
    std::memcpy(&headerSize, dib, sizeof(headerSize));
    if (headerSize < sizeof(BITMAPCOREHEADER) || headerSize > dibSize)
        return false;

    uint64_t extraBytes = 0;
    if (headerSize == sizeof(BITMAPCOREHEADER)) {
        BITMAPCOREHEADER bc{};
        std::memcpy(&bc, dib, sizeof(bc));
        if (bc.bcBitCount <= 8)
            extraBytes = (1ULL << bc.bcBitCount) * sizeof(RGBTRIPLE);
    } else if (headerSize >= sizeof(BITMAPINFOHEADER)) {
        BITMAPINFOHEADER bih{};
        std::memcpy(&bih, dib, sizeof(bih));
        if (bih.biCompression == BI_BITFIELDS && headerSize == sizeof(BITMAPINFOHEADER))
            extraBytes = 3ULL * sizeof(DWORD);
        if (bih.biBitCount <= 8) {
            const uint64_t maxColors = 1ULL << bih.biBitCount;
            if (bih.biClrUsed > 256u)
                return false;
            const uint64_t colors = bih.biClrUsed != 0 ? std::min<uint64_t>(bih.biClrUsed, maxColors) : maxColors;
            extraBytes += colors * sizeof(RGBQUAD);
        } else if (bih.biClrUsed > 0) {
            if (bih.biClrUsed > 256u)
                return false;
            extraBytes += static_cast<uint64_t>(bih.biClrUsed) * sizeof(RGBQUAD);
        }
    } else {
        return false;
    }

    if (static_cast<uint64_t>(headerSize) + extraBytes > dibSize)
        return false;
    const uint64_t totalSize = sizeof(BITMAPFILEHEADER) + static_cast<uint64_t>(dibSize);
    const uint64_t pixelOffset = sizeof(BITMAPFILEHEADER) + static_cast<uint64_t>(headerSize) + extraBytes;
    if (totalSize > (std::numeric_limits<DWORD>::max)() || pixelOffset > totalSize)
        return false;

    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfSize = static_cast<DWORD>(totalSize);
    bfh.bfOffBits = static_cast<DWORD>(pixelOffset);

    outBmp.resize(static_cast<size_t>(totalSize));
    std::memcpy(outBmp.data(), &bfh, sizeof(bfh));
    std::memcpy(outBmp.data() + sizeof(bfh), dib, dibSize);
    return true;
}

bool DecodeScaledImage(IWICImagingFactory* wic, const std::vector<uint8_t>& bytes, int maxW, int maxH, IconImage& out, int* srcWOut, int* srcHOut)
{
    if (!wic || bytes.empty() || maxW <= 0 || maxH <= 0)
        return false;
    winrt::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.put())))
        return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size()))))
        return false;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())))
        return false;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())))
        return false;
    UINT srcW = 0, srcH = 0;
    if (FAILED(frame->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0)
        return false;
    if (srcWOut)
        *srcWOut = static_cast<int>(srcW);
    if (srcHOut)
        *srcHOut = static_cast<int>(srcH);

    const auto [dstW, dstH] = FitImageBounds(static_cast<int>(srcW), static_cast<int>(srcH), maxW, maxH);
    winrt::com_ptr<IWICBitmapSource> source = frame;
    if (dstW != static_cast<int>(srcW) || dstH != static_cast<int>(srcH)) {
        winrt::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(scaler.put())) ||
            FAILED(scaler->Initialize(frame.get(), static_cast<UINT>(dstW), static_cast<UINT>(dstH), WICBitmapInterpolationModeFant)))
            return false;
        source = scaler;
    }

    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(source.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    const UINT stride = static_cast<UINT>(dstW) * 4u;
    std::vector<uint8_t> pixels(static_cast<size_t>(stride) * static_cast<size_t>(dstH));
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data())))
        return false;
    out = IconImage::FromBgra(dstW, dstH, std::move(pixels));
    return !out.Empty();
}

bool InspectPngBytes(IWICImagingFactory* wic, const uint8_t* bytes, size_t size, int& outW, int& outH)
{
    outW = 0;
    outH = 0;
    if (!wic || !bytes || size == 0 || size > kMaxImageBytes)
        return false;
    winrt::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.put())))
        return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(size))))
        return false;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())))
        return false;
    GUID container{};
    if (FAILED(decoder->GetContainerFormat(&container)) || container != GUID_ContainerFormatPng)
        return false;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())))
        return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > kMaxImageDim || h > kMaxImageDim)
        return false;
    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

bool EncodeDibBytesToPng(IWICImagingFactory* wic, const uint8_t* dib, size_t dibSize, std::vector<uint8_t>& outPng, int& outW, int& outH)
{
    outPng.clear();
    outW = 0;
    outH = 0;
    std::vector<uint8_t> bmp;
    return BuildBmpFileFromDib(dib, dibSize, bmp) && EncodeImageToPng(wic, bmp.data(), bmp.size(), outPng, outW, outH);
}

bool EncodeImageToPng(IWICImagingFactory* wic, const uint8_t* bytes, size_t size, std::vector<uint8_t>& outPng, int& outW, int& outH)
{
    outPng.clear();
    outW = 0;
    outH = 0;
    if (!wic)
        return false;
    winrt::com_ptr<IWICStream> inStream;
    if (FAILED(wic->CreateStream(inStream.put())))
        return false;
    if (FAILED(inStream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(size))))
        return false;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(inStream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())))
        return false;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())))
        return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > kMaxImageDim || h > kMaxImageDim)
        return false;

    WICPixelFormatGUID srcFmt{};
    if (FAILED(frame->GetPixelFormat(&srcFmt)))
        return false;
    WICPixelFormatGUID dstFmt = HasAlphaFormat(srcFmt) ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(frame.get(), dstFmt, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    winrt::com_ptr<IStream> outStream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, outStream.put())))
        return false;
    winrt::com_ptr<IWICBitmapEncoder> encoder;
    winrt::com_ptr<IWICBitmapFrameEncode> encFrame;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) || FAILED(encoder->Initialize(outStream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(encFrame.put(), nullptr)) || FAILED(encFrame->Initialize(nullptr)) || FAILED(encFrame->SetSize(w, h)) ||
        FAILED(encFrame->SetPixelFormat(&dstFmt)) || FAILED(encFrame->WriteSource(conv.get(), nullptr)) || FAILED(encFrame->Commit()) ||
        FAILED(encoder->Commit()))
        return false;

    if (!ReadStreamBytes(outStream.get(), outPng))
        return false;
    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

bool DecodePngToDibV5(IWICImagingFactory* wic, const std::vector<uint8_t>& pngBytes, std::vector<uint8_t>& outDibV5)
{
    outDibV5.clear();
    if (!wic || pngBytes.empty() || pngBytes.size() > kMaxImageBytes)
        return false;

    winrt::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.put())))
        return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(pngBytes.data()), static_cast<DWORD>(pngBytes.size()))))
        return false;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())))
        return false;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())))
        return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > kMaxImageDim || h > kMaxImageDim)
        return false;

    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    const uint64_t stride = static_cast<uint64_t>(w) * 4ULL;
    const uint64_t pixelsBytes = stride * static_cast<uint64_t>(h);
    if (pixelsBytes > kMaxDibReadBytes || sizeof(BITMAPV5HEADER) + pixelsBytes > (std::numeric_limits<DWORD>::max)())
        return false;

    std::vector<uint8_t> topDown(static_cast<size_t>(pixelsBytes));
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(topDown.size()), topDown.data())))
        return false;

    BITMAPV5HEADER hdr{};
    hdr.bV5Size = sizeof(BITMAPV5HEADER);
    hdr.bV5Width = static_cast<LONG>(w);
    hdr.bV5Height = static_cast<LONG>(h); // positive = bottom-up DIB for maximum app compatibility
    hdr.bV5Planes = 1;
    hdr.bV5BitCount = 32;
    hdr.bV5Compression = BI_BITFIELDS;
    hdr.bV5SizeImage = static_cast<DWORD>(pixelsBytes);
    hdr.bV5RedMask = 0x00FF0000;
    hdr.bV5GreenMask = 0x0000FF00;
    hdr.bV5BlueMask = 0x000000FF;
    hdr.bV5AlphaMask = 0xFF000000;
    hdr.bV5CSType = 0x73524742; // LCS_sRGB
    hdr.bV5Intent = LCS_GM_IMAGES;

    outDibV5.resize(sizeof(BITMAPV5HEADER) + static_cast<size_t>(pixelsBytes));
    std::memcpy(outDibV5.data(), &hdr, sizeof(hdr));
    uint8_t* dst = outDibV5.data() + sizeof(BITMAPV5HEADER);
    const size_t rowBytes = static_cast<size_t>(stride);
    for (UINT row = 0; row < h; ++row) {
        const size_t srcRow = static_cast<size_t>(h - 1u - row);
        std::memcpy(dst + static_cast<size_t>(row) * rowBytes, topDown.data() + srcRow * rowBytes, rowBytes);
    }
    return true;
}

} // namespace atrium::clipboard
