#include "platform/windows/ImageClipboardPayload.h"

#include <ole2.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>; // 合成图片的字节数组。
using Microsoft::WRL::ComPtr;
using smk::windows::ImageReadDiagnostics;
using smk::windows::is_retryable_clipboard_error;
using smk::windows::read_image_payload;

int failures = 0;

void expect(bool condition, const char* message) {
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << message << '\n';
    }
}

struct TestFormat {
    CLIPFORMAT id; // 系统分配的剪贴板格式编号。
    HRESULT query; // 模拟格式可用性查询的返回码。
    HRESULT retrieval; // 模拟读取传输介质的返回码。
    Bytes bytes; // 读取成功时返回的合成数据。
};

// 使用进程内 IDataObject（数据交换接口）模拟来源，无需打开或替换系统剪贴板。
class TestDataObject final : public IDataObject {
public:
    explicit TestDataObject(std::span<const TestFormat> formats) : formats_(formats) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != IID_IUnknown && iid != IID_IDataObject) return E_NOINTERFACE;
        *result = static_cast<IDataObject*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
        if (!format || !medium) return E_POINTER;
        *medium = {};
        const auto* source = find_format(*format);
        if (!source) return DV_E_FORMATETC;
        if (FAILED(source->retrieval)) return source->retrieval;
        HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, source->bytes.size());
        if (!global) return E_OUTOFMEMORY;
        void* destination = GlobalLock(global);
        if (!destination) {
            GlobalFree(global);
            return E_OUTOFMEMORY;
        }
        std::memcpy(destination, source->bytes.data(), source->bytes.size());
        GlobalUnlock(global);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = global;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
        if (!format) return E_POINTER;
        const auto* source = find_format(*format);
        return source ? source->query : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    const TestFormat* find_format(const FORMATETC& requested) const {
        if (!(requested.tymed & TYMED_HGLOBAL)) return nullptr;
        for (const auto& format : formats_) {
            if (format.id == requested.cfFormat) return &format;
        }
        return nullptr;
    }

    ULONG references_ = 1; // 单线程内的 COM（组件对象模型）引用计数。
    std::span<const TestFormat> formats_; // 由当前测试的格式数组持有数据。
};

auto read_fixture(std::span<const TestFormat> formats, ImageReadDiagnostics& diagnostics) {
    ComPtr<IDataObject> source;
    source.Attach(new TestDataObject(formats));
    return read_image_payload(source.Get(), &diagnostics);
}

Bytes small_dib() {
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(header);
    header.biWidth = 2;
    header.biHeight = 3;
    header.biPlanes = 1;
    header.biBitCount = 24;
    header.biCompression = BI_RGB;
    // 24 位 DIB（设备无关位图）每行补齐到四字节边界。
    Bytes bytes(sizeof(header) + 8 * 3, 0x7a);
    std::memcpy(bytes.data(), &header, sizeof(header));
    return bytes;
}

Bytes large_dib() {
    constexpr LONG edge = 3072;
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = edge;
    header.bV5Height = -edge;
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_RGB;
    constexpr auto count = static_cast<std::size_t>(edge) * edge;
    Bytes bytes(sizeof(header) + count * sizeof(std::uint32_t));
    std::memcpy(bytes.data(), &header, sizeof(header));
    // 生成固定的高熵像素，确保位图可解码但规范化后的 PNG（无损图片）超过字节预算。
    std::uint32_t pixel = 0x3024ca87U;
    for (std::size_t index = 0; index < count; ++index) {
        pixel ^= pixel << 13;
        pixel ^= pixel >> 17;
        pixel ^= pixel << 5;
        std::memcpy(bytes.data() + sizeof(header) + index * sizeof(pixel), &pixel, sizeof(pixel));
    }
    return bytes;
}

void test_temporary_failure(CLIPFORMAT png) {
    ImageReadDiagnostics diagnostics;
    const std::array delayed{TestFormat{png, S_OK, RPC_E_SERVERCALL_RETRYLATER, {}}};
    expect(!read_fixture(delayed, diagnostics), "temporary source failure produces no image");
    expect(diagnostics.image_format_available, "source advertises an image despite delayed rendering");
    expect(diagnostics.retryable_failure, "temporary source failure is retryable");
    expect(diagnostics.last_result == RPC_E_SERVERCALL_RETRYLATER, "missing formats do not replace the source error");

    expect(!read_fixture({}, diagnostics), "object offering no image produces no image");
    expect(!diagnostics.image_format_available && !diagnostics.retryable_failure,
        "unsupported formats are permanent and diagnostics reset on each read");
    expect(diagnostics.last_result == DV_E_FORMATETC, "unsupported source retains format failure code");

    const std::array unconfirmed{TestFormat{png, E_NOTIMPL, E_PENDING, {}}};
    expect(!read_fixture(unconfirmed, diagnostics), "data not yet rendered produces no image");
    expect(!diagnostics.image_format_available && diagnostics.retryable_failure && diagnostics.last_result == E_PENDING,
        "unconfirmed source reports its temporary failure without claiming format support");
}

void test_get_data_query_disagreement(CLIPFORMAT png) {
    ImageReadDiagnostics diagnostics;
    for (const HRESULT failure : {E_FAIL, DV_E_FORMATETC}) {
        const std::array pending{TestFormat{png, S_OK, failure, {}}};
        expect(!read_fixture(pending, diagnostics)
            && diagnostics.image_format_available && diagnostics.retryable_failure && diagnostics.last_result == failure,
            "advertised format with a generic retrieval failure can wait for delayed rendering");
    }

    const std::array temporarily_unknown{TestFormat{png, RPC_E_SERVERCALL_RETRYLATER, E_FAIL, {}}};
    expect(!read_fixture(temporarily_unknown, diagnostics)
        && !diagnostics.image_format_available && diagnostics.retryable_failure
        && diagnostics.last_result == RPC_E_SERVERCALL_RETRYLATER,
        "temporary availability-query failure remains visible after generic retrieval failure");

    const std::array wrong_medium{TestFormat{png, S_OK, DV_E_TYMED, {}}};
    expect(!read_fixture(wrong_medium, diagnostics)
        && diagnostics.image_format_available && !diagnostics.retryable_failure && diagnostics.last_result == DV_E_TYMED,
        "unsupported medium remains permanent even for an advertised format");

    const std::array unadvertised{TestFormat{png, E_NOTIMPL, E_FAIL, {}}};
    expect(!read_fixture(unadvertised, diagnostics)
        && !diagnostics.image_format_available && !diagnostics.retryable_failure && diagnostics.last_result == E_FAIL,
        "generic retrieval failure alone does not justify retrying a format");
}

void test_fallback_from_corrupt_data(CLIPFORMAT png) {
    const std::array formats{
        TestFormat{png, S_OK, S_OK, {0x89, 0x50, 0x4e, 0x47}},
        TestFormat{CF_DIB, E_NOTIMPL, S_OK, small_dib()}
    };
    ImageReadDiagnostics diagnostics;
    auto payload = read_fixture(formats, diagnostics);
    expect(payload && payload->valid() && payload->width == 2 && payload->height == 3 && !payload->preview_png.empty(),
        "invalid preferred format falls back to 24-bit DIB despite unavailable QueryGetData");
    expect(diagnostics.image_format_available && !diagnostics.retryable_failure && FAILED(diagnostics.last_result),
        "corrupt preferred format reports a permanent decode failure");
}

void test_fallback_after_encoding_budget() {
    const std::array formats{
        TestFormat{CF_DIBV5, S_OK, S_OK, large_dib()},
        TestFormat{CF_DIB, S_OK, S_OK, small_dib()}
    };
    ImageReadDiagnostics diagnostics;
    auto payload = read_fixture(formats, diagnostics);
    expect(payload && payload->valid() && payload->width == 2 && payload->height == 3,
        "valid preferred bitmap exceeding the encoded budget falls back to a smaller image");
    expect(diagnostics.image_format_available && !diagnostics.retryable_failure
        && diagnostics.last_result == HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE),
        "encoded byte budget is permanent and retains its specific error");
}

void test_clean_read() {
    const std::array formats{TestFormat{CF_DIB, DV_E_FORMATETC, S_OK, small_dib()}};
    ImageReadDiagnostics diagnostics{true, true, E_PENDING};
    const auto payload = read_fixture(formats, diagnostics);
    expect(payload && payload->valid() && !payload->sha256.empty(),
        "regular image captures successfully even if availability query does not advertise it");
    expect(diagnostics.image_format_available && !diagnostics.retryable_failure && diagnostics.last_result == S_OK,
        "successful direct read clears previous diagnostics");
    expect(is_retryable_clipboard_error(CLIPBRD_E_CANT_OPEN)
        && is_retryable_clipboard_error(RPC_E_DISCONNECTED)
        && is_retryable_clipboard_error(E_OUTOFMEMORY), "busy clipboard, disconnected source and resource pressure are retryable");
    expect(!is_retryable_clipboard_error(DV_E_TYMED) && !is_retryable_clipboard_error(WINCODEC_ERR_BADIMAGE),
        "unsupported media and damaged images are permanent");
}
}

int main() {
    if (FAILED(OleInitialize(nullptr))) return EXIT_FAILURE;
    const auto png = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"PNG"));
    test_temporary_failure(png);
    test_get_data_query_disagreement(png);
    test_fallback_from_corrupt_data(png);
    test_fallback_after_encoding_budget();
    test_clean_read();
    OleUninitialize();
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
