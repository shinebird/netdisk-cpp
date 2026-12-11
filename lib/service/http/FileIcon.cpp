#include "netdisk-cpp/service/http/FileIcon.hpp"
#include "netdisk-cpp/embed_data/EmbedData.hpp"

#ifdef _WIN32
    #include "netdisk-cpp/mime_types/MimeTypes.hpp"

    #include <algorithm>
    #include <string_view>

    #include <boost/scope/scope_exit.hpp>

    #include <shobjidl.h>
    #include <wincodec.h>
    #include <windows.h>
    #include <wrl/client.h>
#endif

namespace netdisk::service::http
{
#ifdef _WIN32
    namespace
    {
        using Microsoft::WRL::ComPtr;

        auto encodePng(HBITMAP bitmap) -> std::string
        {
            ComPtr<IWICImagingFactory> factory;
            ComPtr<IWICBitmap> source;
            ComPtr<IStream> stream;
            ComPtr<IWICBitmapEncoder> encoder;
            ComPtr<IWICBitmapFrameEncode> frame;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&factory))) ||
                FAILED(factory->CreateBitmapFromHBITMAP(bitmap, nullptr,
                                                        WICBitmapUsePremultipliedAlpha, &source)) ||
                FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
                FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
                FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
                FAILED(encoder->CreateNewFrame(&frame, nullptr)) ||
                FAILED(frame->Initialize(nullptr)))
                return {};
            WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
            ComPtr<IWICBitmapSource> converted;
            if (FAILED(frame->SetPixelFormat(&format)) ||
                FAILED(WICConvertBitmapSource(format, source.Get(), &converted)) ||
                FAILED(frame->WriteSource(converted.Get(), nullptr)) || FAILED(frame->Commit()) ||
                FAILED(encoder->Commit()))
                return {};
            STATSTG info{};
            if (FAILED(stream->Stat(&info, STATFLAG_NONAME)) || info.cbSize.HighPart != 0 ||
                FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr)))
                return {};
            std::string bytes(info.cbSize.LowPart, '\0');
            ULONG count{};
            if (FAILED(stream->Read(bytes.data(), info.cbSize.LowPart, &count)) ||
                count != bytes.size())
                return {};
            return bytes;
        }

        auto shellIcon(const std::filesystem::path& path, bool folder, bool large) -> std::string
        {
            const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE)
                return {};
            boost::scope::scope_exit uninitialize(
                [&]
                {
                    if (SUCCEEDED(initialized))
                        CoUninitialize();
                });
            ComPtr<IShellItemImageFactory> item;
            if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))))
                return {};
            auto extension = path.extension().u8string();
            std::string key(extension.begin(), extension.end());
            std::ranges::transform(
                key, key.begin(), [](char c)
                { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; });
            const bool thumbnail =
                !folder &&
                std::ranges::any_of(utils::mime_type::getMimeTypes(key), [](std::string_view type)
                                    { return type.starts_with("image/"); });
            const int edge = large ? 1024 : 256;
            HBITMAP bitmap{};
            if (FAILED(item->GetImage({edge, edge},
                                      thumbnail ? SIIGBF_RESIZETOFIT : SIIGBF_ICONONLY, &bitmap)))
                return {};
            boost::scope::scope_exit release([&] { DeleteObject(bitmap); });
            return encodePng(bitmap);
        }
    } // namespace
#endif

    auto getFileIcon(const std::filesystem::path& path, bool large)
        -> std::expected<std::string, std::error_code>
    {
        std::error_code ec;
        const auto status = std::filesystem::status(path, ec);
        if (ec)
            return std::unexpected(ec);
        if (!std::filesystem::exists(status))
            return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
        const bool folder = std::filesystem::is_directory(status);
#ifdef _WIN32
        auto absolute = std::filesystem::absolute(path, ec);
        if (!ec)
        {
            auto png = shellIcon(absolute.make_preferred(), folder, large);
            if (!png.empty())
                return png;
        }
#endif
        const auto bytes =
            data::getEmbedData(folder ? "/preview/folder.png" : "/preview/file.png").first;
        return std::string(bytes.begin(), bytes.end());
    }
} // namespace netdisk::service::http
