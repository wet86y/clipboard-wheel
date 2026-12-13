#include "platform/windows/ImageClipboardPayload.h"
#include "platform/windows/DiagnosticLog.h"
#include "platform/windows/NativeClipboardPayload.h"

#include <bcrypt.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <chrono>
#include <new>

namespace smk::windows {
namespace {
using Microsoft::WRL::ComPtr;
constexpr DWORD kBiAlphaBitfields = 6;
constexpr HRESULT kImageByteBudgetExceeded = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);

// 仅串行化完整图片转换。实时取数和回放排在系统历史补入之前，避免在锁中调用外部取数接口。
SRWLOCK conversion_lock = SRWLOCK_INIT; // 仅保护许可状态。
CONDITION_VARIABLE conversion_ready = CONDITION_VARIABLE_INIT; // 释放转换许可后唤醒等待者。
bool conversion_active = false; // 是否有正在执行的完整转换。
unsigned realtime_waiters = 0; // 待转换的实时请求数量。
struct ImageConversion final {
    explicit ImageConversion(bool realtime) noexcept {
        AcquireSRWLockExclusive(&conversion_lock);
        if (realtime) ++realtime_waiters;
        while (conversion_active || (!realtime && realtime_waiters))
            SleepConditionVariableSRW(&conversion_ready, &conversion_lock, INFINITE, 0);
        if (realtime) --realtime_waiters;
        conversion_active = true;
        ReleaseSRWLockExclusive(&conversion_lock);
    }
    ~ImageConversion() {
        AcquireSRWLockExclusive(&conversion_lock);
        conversion_active = false;
        ReleaseSRWLockExclusive(&conversion_lock);
        WakeAllConditionVariable(&conversion_ready);
    }
    ImageConversion(const ImageConversion&) = delete;
    ImageConversion& operator=(const ImageConversion&) = delete;
};

#if defined(SMK_DIAGNOSTICS)
// 只记录耗时、临时字节数与固定阶段名，不记录内容。
using ImageClock = std::chrono::steady_clock;
void image_timing(const wchar_t* stage, ImageClock::time_point start, std::size_t bytes) noexcept {
    wchar_t detail[160]{};
    const double elapsed = std::chrono::duration<double, std::milli>(ImageClock::now() - start).count();
    if (std::swprintf(detail, std::size(detail), L"stage=%ls elapsed_ms=%.3f temporary_bytes=%zu",
            stage, elapsed, bytes) > 0) SMK_DIAGNOSTIC_EVENT("clipboard.image_timing", detail);
}
#endif

HRESULT wic_factory(ComPtr<IWICImagingFactory>& factory) {
    const HRESULT newer = CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf()));
    if (SUCCEEDED(newer)) return newer;
    const HRESULT older = CoCreateInstance(CLSID_WICImagingFactory1, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.ReleaseAndGetAddressOf()));
    return FAILED(older) && !is_retryable_clipboard_error(older) && is_retryable_clipboard_error(newer)
        ? newer : older;
}

HRESULT last_win32_error_or(HRESULT fallback) noexcept {
    const DWORD error = GetLastError();
    return error == ERROR_SUCCESS ? fallback : HRESULT_FROM_WIN32(error);
}

void log_image_read_failure([[maybe_unused]] const wchar_t* stage, [[maybe_unused]] CLIPFORMAT format,
    [[maybe_unused]] HRESULT result) noexcept {
#if defined(SMK_DIAGNOSTICS)
    wchar_t details[100]{};
    const int length = std::swprintf(details, std::size(details), L"stage=%ls format=%u hr=0x%08lX",
        stage, static_cast<unsigned int>(format), static_cast<unsigned long>(result));
    if (length > 0) SMK_DIAGNOSTIC_EVENT("clipboard.image_read_failed", details);
#endif
}

struct ClipboardMedium {
    STGMEDIUM value{}; // 成功取数后拥有的 OLE（对象链接与嵌入）传输介质。
    bool acquired = false; // GetData（取数）成功后由调用方释放介质。
    ~ClipboardMedium() { if (acquired) ReleaseStgMedium(&value); }
};

struct LockedGlobal {
    HGLOBAL handle; // 通过 GlobalLock（锁定全局内存）取得访问权的句柄。
    ~LockedGlobal() { GlobalUnlock(handle); }
};

struct ScopedBitmap {
    HBITMAP handle; // 本次转换创建并拥有的 GDI（图形设备接口）位图。
    ~ScopedBitmap() { if (handle) DeleteObject(handle); }
};

bool is_unsupported_image_format(HRESULT result) noexcept {
    return result == DV_E_FORMATETC || result == DV_E_TYMED || result == DV_E_CLIPFORMAT
        || result == DV_E_DVASPECT || result == DV_E_LINDEX || result == E_NOTIMPL;
}

std::wstring hash_bytes(const std::vector<std::uint8_t>& bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr; BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_size = 0, hash_size = 0, transferred = 0;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0
        || BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size), &transferred, 0) < 0
        || BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_size), sizeof(hash_size), &transferred, 0) < 0) {
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); return {};
    }
    struct ProviderGuard {
        BCRYPT_ALG_HANDLE handle;
        ~ProviderGuard() { BCryptCloseAlgorithmProvider(handle, 0); }
    } provider{algorithm};
    std::vector<std::uint8_t> object(object_size), digest(hash_size);
    const bool ok = BCryptCreateHash(algorithm, &hash, object.data(), object_size, nullptr, 0, 0) >= 0
        && BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0) >= 0
        && BCryptFinishHash(hash, digest.data(), hash_size, 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (!ok) return {};
    constexpr wchar_t digits[] = L"0123456789ABCDEF"; std::wstring result; result.reserve(digest.size() * 2);
    for (auto value : digest) { result.push_back(digits[value >> 4]); result.push_back(digits[value & 15]); }
    return result;
}

bool valid_dimensions(UINT width, UINT height) {
    return width > 0 && height > 0 && static_cast<std::uint64_t>(width) * height <= ImageClipboardPayload::kMaxPixels;
}

HRESULT stream_bytes(IStream* stream, std::vector<std::uint8_t>& result) {
    if (!stream) return E_POINTER;
    LARGE_INTEGER zero{};
    const HRESULT seek_status = stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (is_retryable_clipboard_error(seek_status)) return seek_status;
    STATSTG stat{};
    if (SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME)) && stat.cbSize.QuadPart > 0) {
        if (stat.cbSize.QuadPart > ImageClipboardPayload::kMaxEncodedBytes) return kImageByteBudgetExceeded;
        result.reserve(static_cast<std::size_t>(stat.cbSize.QuadPart));
    }
    std::vector<std::uint8_t> buffer(64U * 1024U);
    for (;;) {
        ULONG read = 0;
        const HRESULT status = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &read);
        if (FAILED(status)) return status;
        if (read > buffer.size()) return WINCODEC_ERR_BADIMAGE;
        if (result.size() + read > ImageClipboardPayload::kMaxEncodedBytes) return kImageByteBudgetExceeded;
        result.insert(result.end(), buffer.begin(), buffer.begin() + read);
        if (status == S_FALSE || read == 0) break;
    }
    return result.empty() ? WINCODEC_ERR_BADIMAGE : S_OK;
}

HRESULT global_bytes(HGLOBAL global, std::vector<std::uint8_t>& result,
    std::size_t maximum = ImageClipboardPayload::kMaxEncodedBytes) {
    if (!global) return E_POINTER;
    SetLastError(ERROR_SUCCESS);
    const SIZE_T size = GlobalSize(global);
    if (!size) return last_win32_error_or(WINCODEC_ERR_BADIMAGE);
    if (size > maximum) return kImageByteBudgetExceeded;
    SetLastError(ERROR_SUCCESS);
    const auto* memory = static_cast<const std::uint8_t*>(GlobalLock(global));
    if (!memory) return last_win32_error_or(WINCODEC_ERR_BADIMAGE);
    const LockedGlobal locked{global};
    result.assign(memory, memory + size);
    return S_OK;
}

HRESULT medium_bytes(const STGMEDIUM& medium, std::vector<std::uint8_t>& result) {
    if (medium.tymed == TYMED_HGLOBAL) return global_bytes(medium.hGlobal, result);
    if (medium.tymed == TYMED_ISTREAM) return stream_bytes(medium.pstm, result);
    return DV_E_TYMED;
}

HRESULT decode_encoded(const std::vector<std::uint8_t>& encoded,
    UINT& width, UINT& height, std::vector<std::uint8_t>& pixels) {
    if (encoded.empty()) return WINCODEC_ERR_BADIMAGE;
    if (encoded.size() > ImageClipboardPayload::kMaxEncodedBytes) return kImageByteBudgetExceeded;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    HRESULT result = wic_factory(factory);
    if (FAILED(result)
        || FAILED(result = factory->CreateStream(stream.GetAddressOf()))
        || FAILED(result = stream->InitializeFromMemory(const_cast<BYTE*>(encoded.data()), static_cast<DWORD>(encoded.size())))
        || FAILED(result = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf()))
        || FAILED(result = decoder->GetFrame(0, frame.GetAddressOf()))
        || FAILED(result = frame->GetSize(&width, &height))) return result;
    if (!valid_dimensions(width, height)) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    if (FAILED(result = factory->CreateFormatConverter(converter.GetAddressOf()))
        || FAILED(result = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return result;
    pixels.resize(static_cast<std::size_t>(width) * height * 4);
    return converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data());
}

HRESULT decode_bitmap(HBITMAP bitmap, UINT& width, UINT& height, std::vector<std::uint8_t>& pixels) {
    if (!bitmap) return E_POINTER;
    BITMAP details{};
    SetLastError(ERROR_SUCCESS);
    if (!GetObjectW(bitmap, sizeof(details), &details)) return last_win32_error_or(WINCODEC_ERR_BADIMAGE);
    width = static_cast<UINT>(std::abs(static_cast<std::int64_t>(details.bmWidth)));
    height = static_cast<UINT>(std::abs(static_cast<std::int64_t>(details.bmHeight)));
    if (!valid_dimensions(width, height)) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(width);
    info.bmiHeader.biHeight = -static_cast<LONG>(height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    pixels.resize(static_cast<std::size_t>(width) * height * 4);
    SetLastError(ERROR_SUCCESS);
    HDC dc = GetDC(nullptr);
    if (!dc) return last_win32_error_or(HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES));
    SetLastError(ERROR_SUCCESS);
    const int copied = GetDIBits(dc, bitmap, 0, height, pixels.data(), &info, DIB_RGB_COLORS);
    const HRESULT result = copied == static_cast<int>(height) ? S_OK : last_win32_error_or(WINCODEC_ERR_BADIMAGE);
    ReleaseDC(nullptr, dc);
    return result;
}

HRESULT decode_dib(const std::vector<std::uint8_t>& dib, UINT& width, UINT& height, std::vector<std::uint8_t>& pixels) {
    if (dib.size() < sizeof(BITMAPCOREHEADER)) return WINCODEC_ERR_BADIMAGE;
    const auto* header = reinterpret_cast<const BITMAPINFOHEADER*>(dib.data());
    const DWORD header_size = header->biSize;
    WORD bit_count = 0;
    DWORD compression = BI_RGB;
    LONG signed_height = 0;
    std::size_t colors = 0;
    std::size_t color_entry_size = sizeof(RGBQUAD);
    if (header_size == sizeof(BITMAPCOREHEADER)) {
        const auto* core = reinterpret_cast<const BITMAPCOREHEADER*>(dib.data());
        if (!core->bcWidth || !core->bcHeight || core->bcPlanes != 1) return WINCODEC_ERR_BADIMAGE;
        width = core->bcWidth; signed_height = core->bcHeight; bit_count = core->bcBitCount;
        if (bit_count <= 8) colors = 1ULL << bit_count;
        color_entry_size = sizeof(RGBTRIPLE);
    } else {
        if (header_size < sizeof(BITMAPINFOHEADER) || header_size > dib.size()
            || header->biWidth <= 0 || header->biHeight == 0 || header->biPlanes != 1) return WINCODEC_ERR_BADIMAGE;
        width = static_cast<UINT>(header->biWidth); signed_height = header->biHeight;
        bit_count = header->biBitCount; compression = header->biCompression;
        colors = header->biClrUsed;
        if (!colors && bit_count <= 8) colors = 1ULL << bit_count;
    }
    height = static_cast<UINT>(std::abs(static_cast<std::int64_t>(signed_height)));
    if (!valid_dimensions(width, height)) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    if (colors > (dib.size() - header_size) / color_entry_size) return WINCODEC_ERR_BADIMAGE;
    std::size_t offset = header_size + colors * color_entry_size;
    if ((compression == BI_BITFIELDS || compression == kBiAlphaBitfields)
        && header_size == sizeof(BITMAPINFOHEADER)) {
        const std::size_t mask_count = compression == kBiAlphaBitfields ? 4 : 3;
        if (dib.size() - offset < mask_count * sizeof(DWORD)) return WINCODEC_ERR_BADIMAGE;
        offset += mask_count * sizeof(DWORD);
    }
    if (offset >= dib.size()) return WINCODEC_ERR_BADIMAGE;
    if (bit_count && (compression == BI_RGB || compression == BI_BITFIELDS || compression == kBiAlphaBitfields)) {
        const std::size_t stride = ((static_cast<std::size_t>(width) * bit_count + 31U) / 32U) * 4U;
        if (stride > (dib.size() - offset) / height) return WINCODEC_ERR_BADIMAGE;
    } else if (header_size >= sizeof(BITMAPINFOHEADER) && header->biSizeImage > dib.size() - offset) {
        return WINCODEC_ERR_BADIMAGE;
    }
    if (bit_count == 32 && (compression == BI_RGB || compression == BI_BITFIELDS || compression == kBiAlphaBitfields)) {
        const std::size_t stride = static_cast<std::size_t>(width) * 4;
        pixels.resize(stride * height);
        for (UINT row = 0; row < height; ++row) {
            const UINT source_row = signed_height < 0 ? row : height - row - 1;
            std::memcpy(pixels.data() + static_cast<std::size_t>(row) * stride,
                dib.data() + offset + static_cast<std::size_t>(source_row) * stride, stride);
        }
        return S_OK;
    }
    BITMAPV5HEADER destination{};
    destination.bV5Size = sizeof(destination);
    destination.bV5Width = static_cast<LONG>(width);
    destination.bV5Height = -static_cast<LONG>(height);
    destination.bV5Planes = 1;
    destination.bV5BitCount = 32;
    destination.bV5Compression = BI_RGB;
    void* target_pixels = nullptr;
    SetLastError(ERROR_SUCCESS);
    const ScopedBitmap target{CreateDIBSection(nullptr, reinterpret_cast<BITMAPINFO*>(&destination),
        DIB_RGB_COLORS, &target_pixels, nullptr, 0)};
    if (!target.handle || !target_pixels) return last_win32_error_or(WINCODEC_ERR_BADIMAGE);
    SetLastError(ERROR_SUCCESS);
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return last_win32_error_or(HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES));
    SetLastError(ERROR_SUCCESS);
    const HGDIOBJ previous = SelectObject(dc, target.handle);
    HRESULT result = S_OK;
    if (!previous || previous == HGDI_ERROR) {
        result = last_win32_error_or(WINCODEC_ERR_BADIMAGE);
    } else {
        SetLastError(ERROR_SUCCESS);
        const int copied = StretchDIBits(dc, 0, 0, width, height, 0, 0, width, height,
            dib.data() + offset, reinterpret_cast<const BITMAPINFO*>(dib.data()), DIB_RGB_COLORS, SRCCOPY);
        if (copied == 0 || copied == GDI_ERROR) result = last_win32_error_or(WINCODEC_ERR_BADIMAGE);
        SelectObject(dc, previous);
    }
    DeleteDC(dc);
    if (FAILED(result)) return result;
    const auto* converted = static_cast<const std::uint8_t*>(target_pixels);
    pixels.assign(converted, converted + static_cast<std::size_t>(width) * height * 4);
    return S_OK;
}

void repair_zero_alpha(std::vector<std::uint8_t>& pixels) {
    bool any_alpha = false; for (std::size_t i = 3; i < pixels.size(); i += 4) any_alpha |= pixels[i] != 0;
    if (!any_alpha) for (std::size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
}

HRESULT encode_png(const std::vector<std::uint8_t>& pixels, UINT width, UINT height,
    UINT output_width, UINT output_height, std::vector<std::uint8_t>& encoded) {
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<IWICBitmapScaler> scaler;
    HRESULT result = wic_factory(factory);
    if (FAILED(result)
        || FAILED(result = factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGRA, width * 4,
            static_cast<UINT>(pixels.size()), const_cast<BYTE*>(pixels.data()), bitmap.GetAddressOf()))) return result;
    ComPtr<IWICBitmapSource> source = bitmap;
    if (output_width != width || output_height != height) {
        if (FAILED(result = factory->CreateBitmapScaler(scaler.GetAddressOf()))
            || FAILED(result = scaler->Initialize(bitmap.Get(), output_width, output_height,
                WICBitmapInterpolationModeFant))) return result;
        source = scaler;
    }
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    if (FAILED(result = CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf()))
        || FAILED(result = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf()))
        || FAILED(result = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))
        || FAILED(result = encoder->CreateNewFrame(frame.GetAddressOf(), properties.GetAddressOf()))
        || FAILED(result = frame->Initialize(properties.Get()))
        || FAILED(result = frame->SetSize(output_width, output_height))) return result;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    HGLOBAL global = nullptr;
    if (FAILED(result = frame->SetPixelFormat(&format))
        || FAILED(result = frame->WriteSource(source.Get(), nullptr))
        || FAILED(result = frame->Commit())
        || FAILED(result = encoder->Commit())
        || FAILED(result = GetHGlobalFromStream(stream.Get(), &global))) return result;
    return global_bytes(global, encoded);
}

std::optional<ImageClipboardPayload> make_payload(UINT width, UINT height, std::vector<std::uint8_t> pixels,
    HRESULT& status, CLIPFORMAT format = 0, std::stop_token cancellation = {}) {
    status = WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    if (!valid_dimensions(width, height)) return std::nullopt;
    status = WINCODEC_ERR_BADIMAGE;
    if (pixels.size() != static_cast<std::size_t>(width) * height * 4) return std::nullopt;
    if (cancellation.stop_requested()) return std::nullopt;
#if defined(SMK_DIAGNOSTICS)
    const auto encode_start = ImageClock::now();
#endif
    repair_zero_alpha(pixels);
    ImageClipboardPayload result;
    result.width = width;
    result.height = height;
    status = encode_png(pixels, width, height, width, height, result.png);
    if (FAILED(status) || cancellation.stop_requested()) return std::nullopt;
    const double scale = std::min(1.0, static_cast<double>(ImageClipboardPayload::kPreviewMaxEdge) / std::max(width, height));
    const UINT preview_width = std::max(1U, static_cast<UINT>(std::lround(width * scale)));
    const UINT preview_height = std::max(1U, static_cast<UINT>(std::lround(height * scale)));
    HRESULT preview_status = S_OK;
    if (preview_width == width && preview_height == height) result.preview_png = result.png;
    else preview_status = encode_png(pixels, width, height, preview_width, preview_height, result.preview_png);
    if (FAILED(preview_status)) log_image_read_failure(L"encode_preview", format, preview_status);
#if defined(SMK_DIAGNOSTICS)
    image_timing(L"encode", encode_start, pixels.size() + result.png.size() + result.preview_png.size());
    const auto hash_start = ImageClock::now();
#endif
    if (cancellation.stop_requested()) return std::nullopt;
    result.sha256 = hash_bytes(result.png);
#if defined(SMK_DIAGNOSTICS)
    image_timing(L"digest", hash_start, result.png.size());
#endif
    return result;
}

HGLOBAL copy_global(const void* data, std::size_t size) {
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, size); if (!global) return nullptr;
    void* target = GlobalLock(global); if (!target) { GlobalFree(global); return nullptr; }
    std::memcpy(target, data, size); GlobalUnlock(global); return global;
}

HGLOBAL make_dib(const std::vector<std::uint8_t>& png, bool v5) {
    const ImageConversion conversion(true);
    UINT width = 0, height = 0; std::vector<std::uint8_t> pixels;
    if (FAILED(decode_encoded(png, width, height, pixels))) return {};
    const std::size_t header_size = v5 ? sizeof(BITMAPV5HEADER) : sizeof(BITMAPINFOHEADER);
    // 直接填充交给目标的介质，避免再分配一个完整位图副本。
    auto memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, header_size + pixels.size());
    if (!memory) return nullptr;
    auto* target = static_cast<std::uint8_t*>(GlobalLock(memory));
    if (!target) { GlobalFree(memory); return nullptr; }
    const LockedGlobal locked{memory};
    if (v5) {
        auto* header = reinterpret_cast<BITMAPV5HEADER*>(target); header->bV5Size = sizeof(*header);
        header->bV5Width = static_cast<LONG>(width); header->bV5Height = -static_cast<LONG>(height); header->bV5Planes = 1;
        header->bV5BitCount = 32; header->bV5Compression = BI_BITFIELDS; header->bV5RedMask = 0x00FF0000;
        header->bV5GreenMask = 0x0000FF00; header->bV5BlueMask = 0x000000FF; header->bV5AlphaMask = 0xFF000000;
        header->bV5CSType = LCS_sRGB; header->bV5SizeImage = static_cast<DWORD>(pixels.size());
    } else {
        auto* header = reinterpret_cast<BITMAPINFOHEADER*>(target); header->biSize = sizeof(*header);
        header->biWidth = static_cast<LONG>(width); header->biHeight = -static_cast<LONG>(height); header->biPlanes = 1;
        header->biBitCount = 32; header->biCompression = BI_RGB; header->biSizeImage = static_cast<DWORD>(pixels.size());
    }
    std::memcpy(target + header_size, pixels.data(), pixels.size()); return memory;
}

HBITMAP make_bitmap(const std::vector<std::uint8_t>& png) {
    const ImageConversion conversion(true);
    UINT width = 0, height = 0; std::vector<std::uint8_t> pixels;
    if (FAILED(decode_encoded(png, width, height, pixels))) return nullptr;
    BITMAPV5HEADER header{}; header.bV5Size = sizeof(header); header.bV5Width = static_cast<LONG>(width);
    header.bV5Height = -static_cast<LONG>(height); header.bV5Planes = 1; header.bV5BitCount = 32; header.bV5Compression = BI_RGB;
    void* target = nullptr; HDC dc = GetDC(nullptr); HBITMAP bitmap = CreateDIBSection(dc,
        reinterpret_cast<BITMAPINFO*>(&header), DIB_RGB_COLORS, &target, nullptr, 0); ReleaseDC(nullptr, dc);
    if (bitmap && target) std::memcpy(target, pixels.data(), pixels.size()); else if (bitmap) { DeleteObject(bitmap); bitmap = nullptr; }
    return bitmap;
}

class FormatEnumerator final : public IEnumFORMATETC {
public:
    explicit FormatEnumerator(std::vector<FORMATETC> formats) : formats_(std::move(formats)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** value) override {
        if (!value) return E_POINTER; *value = nullptr;
        if (iid == IID_IUnknown || iid == IID_IEnumFORMATETC) { *value = this; AddRef(); return S_OK; } return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG value = --references_; if (!value) delete this; return value; }
    HRESULT STDMETHODCALLTYPE Next(ULONG count, FORMATETC* output, ULONG* fetched) override {
        if (!output || (count != 1 && !fetched)) return E_POINTER; ULONG copied = 0;
        while (copied < count && position_ < formats_.size()) output[copied++] = formats_[position_++];
        if (fetched) *fetched = copied; return copied == count ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG count) override { position_ = std::min(formats_.size(), position_ + count); return position_ < formats_.size() ? S_OK : S_FALSE; }
    HRESULT STDMETHODCALLTYPE Reset() override { position_ = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** result) override try {
        if (!result) return E_POINTER; auto* clone = new FormatEnumerator(formats_); clone->position_ = position_; *result = clone; return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
private:
    std::atomic<ULONG> references_{1}; std::vector<FORMATETC> formats_; std::size_t position_ = 0;
};

class ImageDataObject final : public IDataObject {
public:
    explicit ImageDataObject(std::shared_ptr<const std::vector<std::uint8_t>> png) : png_(std::move(png)) {
        history_ = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"));
        formats_ = {{CF_DIBV5, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}, {CF_DIB, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
            {CF_BITMAP, nullptr, DVASPECT_CONTENT, -1, TYMED_GDI}, {history_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}};
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** value) override {
        if (!value) return E_POINTER; *value = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDataObject) { *value = this; AddRef(); return S_OK; } return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG value = --references_; if (!value) delete this; return value; }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* request, STGMEDIUM* medium) override try {
        if (!request || !medium) return E_POINTER; std::memset(medium, 0, sizeof(*medium));
        if (FAILED(QueryGetData(request))) return DV_E_FORMATETC;
        if (request->cfFormat == CF_DIBV5 || request->cfFormat == CF_DIB) {
            medium->tymed = TYMED_HGLOBAL;
            medium->hGlobal = make_dib(*png_, request->cfFormat == CF_DIBV5);
        } else if (request->cfFormat == CF_BITMAP) { medium->tymed = TYMED_GDI; medium->hBitmap = make_bitmap(*png_); }
        else { const BOOL include = FALSE; medium->tymed = TYMED_HGLOBAL; medium->hGlobal = copy_global(&include, sizeof(include)); }
        return (medium->tymed == TYMED_GDI ? medium->hBitmap != nullptr : medium->hGlobal != nullptr) ? S_OK : E_OUTOFMEMORY;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return DATA_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* request) override {
        if (!request || request->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        for (const auto& format : formats_) if (format.cfFormat == request->cfFormat && (format.tymed & request->tymed)) return S_OK;
        return DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* output) override { if (output) output->ptd = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** result) override try {
        if (!result) return E_POINTER; if (direction != DATADIR_GET) return E_NOTIMPL; *result = new FormatEnumerator(formats_); return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
private:
    std::atomic<ULONG> references_{1};
    std::shared_ptr<const std::vector<std::uint8_t>> png_; // 延迟生成目标位图时复用已校验的原图。
    CLIPFORMAT history_{};
    std::vector<FORMATETC> formats_;
};

HGLOBAL make_encoded_text(std::wstring_view text, UINT code_page) {
    const int count = WideCharToMultiByte(code_page, 0, text.data(), static_cast<int>(text.size()),
        nullptr, 0, nullptr, nullptr);
    if (count < 0) return nullptr;
    std::vector<char> bytes(static_cast<std::size_t>(count) + 1, '\0');
    if (count > 0) WideCharToMultiByte(code_page, 0, text.data(), static_cast<int>(text.size()),
        bytes.data(), count, nullptr, nullptr);
    return copy_global(bytes.data(), bytes.size());
}

class TextDataObject final : public IDataObject {
public:
    TextDataObject(smk::core::ClipboardEntry entry, smk::core::PasteMode mode,
        std::optional<smk::core::ClipboardText> plain_text_override)
        : entry_(std::move(entry)), mode_(mode), plain_text_override_(std::move(plain_text_override)) {
        html_ = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"HTML Format"));
        rtf_ = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"Rich Text Format"));
        csv_ = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"Csv"));
        history_ = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"));
        formats_ = {{CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
            {CF_TEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}};
        if (mode_ == smk::core::PasteMode::formatted) {
            if (!entry_.html_text.empty()) formats_.push_back({html_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            if (!entry_.rtf_text.empty()) formats_.push_back({rtf_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            if (!entry_.csv_text.empty()) formats_.push_back({csv_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
        }
        formats_.push_back({history_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** value) override {
        if (!value) return E_POINTER; *value = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDataObject) { *value = this; AddRef(); return S_OK; }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG value = --references_; if (!value) delete this; return value; }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* request, STGMEDIUM* medium) override try {
        if (!request || !medium) return E_POINTER; std::memset(medium, 0, sizeof(*medium));
        if (FAILED(QueryGetData(request))) return DV_E_FORMATETC;
        medium->tymed = TYMED_HGLOBAL;
        const auto& text = plain_text_override_
            ? *plain_text_override_
            : (entry_.plain_text.empty() ? entry_.display_text : entry_.plain_text);
        if (request->cfFormat == CF_UNICODETEXT) {
            medium->hGlobal = copy_global(text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        } else if (request->cfFormat == CF_TEXT) {
            medium->hGlobal = make_encoded_text(text, CP_ACP);
        } else if (request->cfFormat == html_) {
            medium->hGlobal = make_encoded_text(entry_.html_text, CP_UTF8);
        } else if (request->cfFormat == rtf_) {
            medium->hGlobal = make_encoded_text(entry_.rtf_text, CP_UTF8);
        } else if (request->cfFormat == csv_) {
            medium->hGlobal = make_encoded_text(entry_.csv_text, CP_UTF8);
        } else {
            const BOOL include = FALSE;
            medium->hGlobal = copy_global(&include, sizeof(include));
        }
        return medium->hGlobal ? S_OK : E_OUTOFMEMORY;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return DATA_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* request) override {
        if (!request || request->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        for (const auto& format : formats_) if (format.cfFormat == request->cfFormat && (format.tymed & request->tymed)) return S_OK;
        return DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* output) override { if (output) output->ptd = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** result) override try {
        if (!result) return E_POINTER; if (direction != DATADIR_GET) return E_NOTIMPL;
        *result = new FormatEnumerator(formats_); return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
private:
    std::atomic<ULONG> references_{1};
    smk::core::ClipboardEntry entry_;
    smk::core::PasteMode mode_;
    std::optional<smk::core::ClipboardText> plain_text_override_;
    CLIPFORMAT html_{}, rtf_{}, csv_{}, history_{};
    std::vector<FORMATETC> formats_;
};
}

std::optional<ImageClipboardPayload> normalize_png_payload(const std::vector<std::uint8_t>& png) {
    const ImageConversion conversion(false);
    UINT width = 0, height = 0;
    std::vector<std::uint8_t> pixels;
    HRESULT status = decode_encoded(png, width, height, pixels);
    return SUCCEEDED(status) ? make_payload(width, height, std::move(pixels), status) : std::nullopt;
}

std::optional<ImageClipboardPayload> normalize_bgra_payload(
    UINT width, UINT height, const std::vector<std::uint8_t>& pixels) {
    const ImageConversion conversion(false);
    HRESULT status = S_OK;
    return make_payload(width, height, pixels, status);
}

bool is_retryable_clipboard_error(HRESULT result) noexcept {
    switch (result) {
        case CLIPBRD_E_CANT_OPEN:
        case CLIPBRD_E_CANT_CLOSE:
        case RPC_E_CALL_REJECTED:
        case RPC_E_RETRY:
        case RPC_E_SERVERCALL_RETRYLATER:
        case RPC_E_SERVERCALL_REJECTED:
        case RPC_E_DISCONNECTED:
        case RPC_E_SERVER_DIED:
        case RPC_E_SERVER_DIED_DNE:
        case RPC_E_OUT_OF_RESOURCES:
        case CO_E_OBJNOTCONNECTED:
        case OLE_E_NOTRUNNING:
        case E_PENDING:
        case E_OUTOFMEMORY:
        case STG_E_INSUFFICIENTMEMORY:
        case STG_E_LOCKVIOLATION:
        case HRESULT_FROM_WIN32(ERROR_BUSY):
        case HRESULT_FROM_WIN32(ERROR_RETRY):
        case HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY):
        case HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES):
        case HRESULT_FROM_WIN32(ERROR_COMMITMENT_LIMIT):
        case HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE):
        case HRESULT_FROM_WIN32(RPC_S_SERVER_TOO_BUSY):
            return true;
        default:
            return false;
    }
}

std::optional<ImageClipboardPayload> read_image_payload(IDataObject* data, ImageReadDiagnostics* diagnostics,
    std::stop_token cancellation) {
    ImageReadDiagnostics local_diagnostics;
    auto& outcome = diagnostics ? *diagnostics : local_diagnostics;
    outcome = {};
    if (!data) {
        outcome.last_result = E_POINTER;
        return std::nullopt;
    }
    HRESULT unsupported = S_OK;
    const auto record_failure = [&](const wchar_t* stage, CLIPFORMAT format, HRESULT result) {
        outcome.retryable_failure |= is_retryable_clipboard_error(result);
        outcome.last_result = result;
        log_image_read_failure(stage, format, result);
    };
    const auto read_format = [&](FORMATETC format) -> std::optional<ImageClipboardPayload> {
        if (cancellation.stop_requested()) return std::nullopt;
#if defined(SMK_DIAGNOSTICS)
        const auto read_start = ImageClock::now();
#endif
        const wchar_t* stage = L"get_data";
        try {
            const bool bitmap = format.cfFormat == CF_BITMAP;
            const bool dib = format.cfFormat == CF_DIBV5 || format.cfFormat == CF_DIB;
            constexpr std::size_t kMaximumDibBytes = static_cast<std::size_t>(ImageClipboardPayload::kMaxPixels) * 4U + 4096U;
            UINT width = 0, height = 0;
            std::vector<std::uint8_t> bytes, pixels;
            HRESULT result = S_OK;
            {
                ClipboardMedium medium;
                result = data->GetData(&format, &medium.value);
                if (FAILED(result)) {
                    // 部分来源的 QueryGetData（可用性查询）与实际取数不一致，先尝试实际取数。
                    const HRESULT available = data->QueryGetData(&format);
                    const bool advertised = available == S_OK;
                    outcome.image_format_available |= advertised;
                    // 已公布的同一种格式取数失败，可能是来源尚未完成延迟渲染。
                    if (advertised && (result == E_FAIL || result == DV_E_FORMATETC)) {
                        outcome.retryable_failure = true;
                    }
                    if (advertised || !is_unsupported_image_format(result)) {
                        record_failure(stage, format.cfFormat, result);
                    } else {
                        unsupported = result;
                    }
                    if (!is_retryable_clipboard_error(result) && is_retryable_clipboard_error(available)) {
                        record_failure(L"query_data", format.cfFormat, available);
                    }
                    return std::nullopt;
                }
                medium.acquired = true;
                outcome.image_format_available = true;
                if (cancellation.stop_requested()) return std::nullopt;
                stage = bitmap ? L"decode_bitmap" : L"read_medium";
                if (bitmap) {
#if defined(SMK_DIAGNOSTICS)
                    image_timing(L"read", read_start, 0);
#endif
                    const ImageConversion conversion(true);
                    if (cancellation.stop_requested()) return std::nullopt;
#if defined(SMK_DIAGNOSTICS)
                    const auto decode_start = ImageClock::now();
#endif
                    result = medium.value.tymed == TYMED_GDI
                        ? decode_bitmap(medium.value.hBitmap, width, height, pixels) : DV_E_TYMED;
#if defined(SMK_DIAGNOSTICS)
                    image_timing(L"decode", decode_start, pixels.size());
#endif
                } else if (dib) {
                    result = medium.value.tymed == TYMED_HGLOBAL
                        ? global_bytes(medium.value.hGlobal, bytes, kMaximumDibBytes) : DV_E_TYMED;
                } else {
                    result = medium_bytes(medium.value, bytes);
                }
            } // 归还外部介质前必须让出转换许可，避免重入取数阻塞自身。
            if (cancellation.stop_requested()) return std::nullopt;
#if defined(SMK_DIAGNOSTICS)
            if (!bitmap) image_timing(L"read", read_start, bytes.size());
#endif
            if (FAILED(result)) { record_failure(stage, format.cfFormat, result); return std::nullopt; }
            const ImageConversion conversion(true);
            if (cancellation.stop_requested()) return std::nullopt;
            if (!bitmap) {
#if defined(SMK_DIAGNOSTICS)
                const auto decode_start = ImageClock::now();
#endif
                stage = dib ? L"decode_dib" : L"decode_encoded";
                result = dib ? decode_dib(bytes, width, height, pixels) : decode_encoded(bytes, width, height, pixels);
#if defined(SMK_DIAGNOSTICS)
                image_timing(L"decode", decode_start, bytes.size() + pixels.size());
#endif
            }
            if (SUCCEEDED(result)) {
                std::vector<std::uint8_t>().swap(bytes); // 编码前释放已解码的输入副本。
                stage = L"encode_png";
                if (auto payload = make_payload(width, height, std::move(pixels), result, format.cfFormat, cancellation)) {
                    return payload;
                }
            }
            record_failure(stage, format.cfFormat, result);
        } catch (const std::bad_alloc&) {
            record_failure(stage, format.cfFormat, E_OUTOFMEMORY);
        }
        return std::nullopt;
    };

    const std::array<const wchar_t*, 12> encoded_names{L"PNG", L"image/png", L"JFIF", L"JPEG", L"JPG",
        L"image/jpeg", L"image/jpg", L"GIF", L"image/gif", L"BMP", L"image/bmp", L"Bitmap"};
    for (const auto* name : encoded_names) {
        SetLastError(ERROR_SUCCESS);
        const auto format = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(name));
        if (!format) {
            record_failure(L"register_format", 0, last_win32_error_or(E_FAIL));
            continue;
        }
        if (auto payload = read_format({format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL | TYMED_ISTREAM})) return payload;
    }
    for (const auto format : std::array<CLIPFORMAT, 2>{CF_DIBV5, CF_DIB}) {
        if (auto payload = read_format({format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL})) return payload;
    }
    if (auto payload = read_format({CF_BITMAP, nullptr, DVASPECT_CONTENT, -1, TYMED_GDI})) return payload;
    if (outcome.last_result == S_OK) outcome.last_result = unsupported;
    return std::nullopt;
}

ComPtr<IDataObject> create_image_data_object(const ImageClipboardPayload& payload) {
    ComPtr<IDataObject> result; if (payload.valid()) result.Attach(new ImageDataObject(std::make_shared<const std::vector<std::uint8_t>>(payload.png))); return result;
}

ComPtr<IDataObject> create_clipboard_data_object(
    const smk::core::ClipboardEntry& entry, smk::core::PasteMode mode,
    std::optional<smk::core::ClipboardText> plain_text_override) {
    if (entry.is_image_content && entry.has_image()) {
        ComPtr<IDataObject> fallback;
        if (entry.normalized_image && valid_dimensions(entry.image_width, entry.image_height)
            && entry.image_bytes().size() <= ImageClipboardPayload::kMaxEncodedBytes) {
            fallback.Attach(new ImageDataObject(entry.image_png_bytes));
        } else {
            // 旧入口或外部构造的数据仍经过原有校验。
            auto payload = normalize_png_payload(entry.image_bytes());
            if (!payload) return {};
            fallback.Attach(new ImageDataObject(
                std::make_shared<const std::vector<std::uint8_t>>(std::move(payload->png))));
        }
        return entry.has_native_image_payload()
            ? create_native_image_data_object(entry.native_image_payload, fallback.Get())
            : fallback;
    }
    ComPtr<IDataObject> result;
    result.Attach(new TextDataObject(entry, mode, std::move(plain_text_override)));
    return result;
}

} // namespace smk::windows
