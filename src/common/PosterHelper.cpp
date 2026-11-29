#include "PosterHelper.h"

#include <unknwn.h>
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.UserProfile.h>

#include <vector>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace Pryslo {

static bool SaveBgr32ToJpeg(const BYTE* pixels, UINT width, UINT height, INT stride, const wchar_t* outPath)
{
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return false;

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) return false;

    hr = stream->InitializeFromFilename(outPath, GENERIC_WRITE);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder);
    if (FAILED(hr)) return false;

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr)) return false;

    if (props) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT var;
        VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = 0.88f;
        props->Write(1, &opt, &var);
    }

    hr = frame->Initialize(props.Get());
    if (FAILED(hr)) return false;

    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return false;

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGR;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) return false;

    UINT rowBytes = width * 4;
    std::vector<BYTE> topDown;
    const BYTE* writePtr = pixels;
    UINT writeStride = static_cast<UINT>(stride > 0 ? stride : -stride);

    if (stride < 0) {
        topDown.resize(static_cast<size_t>(rowBytes) * height);
        for (UINT y = 0; y < height; ++y) {
            const BYTE* srcRow = pixels + static_cast<size_t>(height - 1 - y) * writeStride;
            std::memcpy(topDown.data() + static_cast<size_t>(y) * rowBytes, srcRow, rowBytes);
        }
        writePtr = topDown.data();
        writeStride = rowBytes;
    }

    hr = frame->WritePixels(height, writeStride, writeStride * height, const_cast<BYTE*>(writePtr));
    if (FAILED(hr)) return false;

    hr = frame->Commit();
    if (FAILED(hr)) return false;

    return SUCCEEDED(encoder->Commit());
}

static bool IsMostlyBlack(const BYTE* pixels, UINT width, UINT height, INT stride)
{
    UINT absStride = static_cast<UINT>(stride > 0 ? stride : -stride);
    UINT64 sum = 0;
    UINT samples = 0;
    UINT stepY = height > 32 ? height / 32 : 1;
    UINT stepX = width > 32 ? width / 32 : 1;
    for (UINT y = 0; y < height; y += stepY) {
        const BYTE* row = pixels + static_cast<size_t>(y) * absStride;
        for (UINT x = 0; x < width; x += stepX) {
            sum += row[x * 4] + row[x * 4 + 1] + row[x * 4 + 2];
            ++samples;
        }
    }
    return samples > 0 && (sum / (samples * 3)) < 8;
}

struct ScopedComApartment {
    bool shouldUninit = false;
    explicit ScopedComApartment(DWORD coInit = COINIT_MULTITHREADED)
    {
        HRESULT hr = CoInitializeEx(nullptr, coInit);
        shouldUninit = SUCCEEDED(hr);
    }
    ~ScopedComApartment()
    {
        if (shouldUninit) CoUninitialize();
    }
};

bool ExtractVideoPosterFrame(const wchar_t* videoPath, const wchar_t* outJpegPath)
{
    ScopedComApartment comScope(COINIT_MULTITHREADED);

    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) return false;

    bool ok = false;
    {
        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 1);
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

        ComPtr<IMFSourceReader> reader;
        hr = MFCreateSourceReaderFromURL(videoPath, attrs.Get(), &reader);
        if (SUCCEEDED(hr)) {
            ComPtr<IMFMediaType> outType;
            MFCreateMediaType(&outType);
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.Get());

            if (SUCCEEDED(hr)) {
                ComPtr<IMFMediaType> actualType;
                reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actualType);

                UINT32 width = 0, height = 0;
                MFGetAttributeSize(actualType.Get(), MF_MT_FRAME_SIZE, &width, &height);

                UINT32 rawStride = 0;
                INT32 stride = 0;
                if (SUCCEEDED(actualType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
                    stride = static_cast<INT32>(rawStride);
                } else {
                    stride = static_cast<INT32>(width * 4);
                }

                ComPtr<IMFSample> bestSample;
                for (int i = 0; i < 12; ++i) {
                    DWORD streamIdx = 0, flags = 0;
                    LONGLONG ts = 0;
                    ComPtr<IMFSample> sample;
                    hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                        &streamIdx, &flags, &ts, &sample);
                    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                    if (!sample) continue;

                    if (!bestSample) bestSample = sample;

                    ComPtr<IMFMediaBuffer> buf;
                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
                        BYTE* data = nullptr;
                        DWORD len = 0;
                        if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                            bool black = IsMostlyBlack(data, width, height, stride);
                            buf->Unlock();
                            if (!black) {
                                bestSample = sample;
                                break;
                            }
                        }
                    }
                }

                if (bestSample && width > 0 && height > 0) {
                    ComPtr<IMFMediaBuffer> buf;
                    if (SUCCEEDED(bestSample->ConvertToContiguousBuffer(&buf))) {
                        BYTE* data = nullptr;
                        DWORD len = 0;
                        if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                            ok = SaveBgr32ToJpeg(data, width, height, stride, outJpegPath);
                            buf->Unlock();
                        }
                    }
                }
            }
        }
    }

    MFShutdown();
    return ok;
}

bool SetSystemLockScreenPoster(const wchar_t* jpegPath)
{
    try {
        ScopedComApartment comScope(COINIT_MULTITHREADED);
        auto file = winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(jpegPath).get();
        winrt::Windows::System::UserProfile::LockScreen::SetImageFileAsync(file).get();
        return true;
    } catch (...) {
        return false;
    }
}

bool SetSystemDesktopPoster(const wchar_t* jpegPath)
{
    return SystemParametersInfoW(
        SPI_SETDESKWALLPAPER,
        0,
        const_cast<wchar_t*>(jpegPath),
        SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

} // namespace Pryslo
