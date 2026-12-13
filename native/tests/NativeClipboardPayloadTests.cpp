#include "platform/windows/NativeClipboardPayload.h"
#include "platform/windows/ClipboardService.h"
#include "platform/windows/ImageClipboardPayload.h"

#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Bytes = std::vector<std::uint8_t>; // 字节数组，仅存放合成测试数据。
int failures = 0;
constexpr CLSID kStorageClass{0xa5522101, 0x43f1, 0x4831, {0xa1, 0x14, 0x70, 0x21, 0x39, 0x51, 0x24, 0x02}};

void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}

struct Medium {
    STGMEDIUM value{}; // 独立拥有的 OLE（对象链接与嵌入）传输介质。
    ~Medium() { if (value.tymed != TYMED_NULL) ReleaseStgMedium(&value); }
};

HGLOBAL new_global(const Bytes& bytes, std::size_t minimum = 0) {
    const auto size = std::max(bytes.size(), minimum);
    HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
    if (!handle) return nullptr;
    void* destination = GlobalLock(handle);
    if (!destination) { GlobalFree(handle); return nullptr; }
    if (!bytes.empty()) std::memcpy(destination, bytes.data(), bytes.size());
    GlobalUnlock(handle);
    return handle;
}

Bytes global_bytes(HGLOBAL handle) {
    if (!handle) return {};
    const auto size = GlobalSize(handle);
    const auto* data = static_cast<const std::uint8_t*>(GlobalLock(handle));
    if (!data) return {};
    Bytes bytes(data, data + size);
    GlobalUnlock(handle);
    return bytes;
}

Bytes stream_bytes(IStream* stream) {
    if (!stream || FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr))) return {};
    Bytes bytes;
    std::array<std::uint8_t, 512> buffer{};
    for (;;) {
        ULONG count = 0;
        const auto result = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &count);
        if (FAILED(result) || bytes.size() + count > 1024U * 1024U) return {};
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + count);
        if (result == S_FALSE || count == 0) return bytes;
    }
}

Bytes medium_bytes(const STGMEDIUM& medium) {
    if (medium.tymed == TYMED_HGLOBAL) return global_bytes(medium.hGlobal);
    if (medium.tymed == TYMED_ISTREAM) return stream_bytes(medium.pstm);
    if (medium.tymed == TYMED_ISTORAGE) {
        ComPtr<IStream> stream;
        if (!medium.pstg || FAILED(medium.pstg->OpenStream(L"payload", nullptr,
                STGM_READ | STGM_SHARE_EXCLUSIVE, 0, stream.GetAddressOf()))) return {};
        return stream_bytes(stream.Get());
    }
    if (medium.tymed == TYMED_ENHMF) {
        const auto size = GetEnhMetaFileBits(medium.hEnhMetaFile, 0, nullptr);
        Bytes bytes(size);
        return size && GetEnhMetaFileBits(medium.hEnhMetaFile, size, bytes.data()) == size ? bytes : Bytes{};
    }
    if (medium.tymed == TYMED_MFPICT) {
        const auto* picture = static_cast<METAFILEPICT*>(GlobalLock(medium.hMetaFilePict));
        if (!picture) return {};
        const auto size = GetMetaFileBitsEx(picture->hMF, 0, nullptr);
        Bytes bytes(size);
        const bool copied = size && GetMetaFileBitsEx(picture->hMF, size, bytes.data()) == size;
        GlobalUnlock(medium.hMetaFilePict);
        return copied ? bytes : Bytes{};
    }
    return {};
}

struct FixtureFormat {
    FORMATETC format{}; // 格式编号、视图、子项索引和介质的完整请求元组。
    Bytes bytes; // 来源为该格式返回的测试字节。
    std::optional<std::size_t> stream_end; // 流中的有效数据末尾；可小于已分配的流容量。
    bool fail = false; // 模拟来源声明格式但暂时无法提供数据。
};

FixtureFormat fixture(const wchar_t* name, DWORD medium, Bytes bytes, LONG index = -1) {
    return {{static_cast<CLIPFORMAT>(RegisterClipboardFormatW(name)), nullptr,
        DVASPECT_CONTENT, index, medium}, std::move(bytes), std::nullopt, false};
}

// 此数据对象只模拟协议，不调用 OleSetClipboard（替换系统剪贴板）或操作办公程序。
class FixtureDataObject final : public IDataObject {
public:
    explicit FixtureDataObject(std::vector<FixtureFormat> formats, bool* destroyed = nullptr,
        bool enumeration_fails = false)
        : formats_(std::move(formats)), destroyed_(destroyed), enumeration_fails_(enumeration_fails) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != IID_IUnknown && iid != IID_IDataObject) return E_NOINTERFACE;
        *result = static_cast<IDataObject*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto count = --references_;
        if (!count) delete this;
        return count;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* request) override {
        return request && find(*request) ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* request, STGMEDIUM* output) override {
        if (!request || !output) return E_POINTER;
        *output = {};
        const auto* item = find(*request);
        if (!item) return DV_E_FORMATETC;
        ++requests;
        if (item->fail) return E_FAIL;
        if (item->format.tymed == TYMED_HGLOBAL) {
            output->hGlobal = new_global(item->bytes);
            if (!output->hGlobal) return E_OUTOFMEMORY;
        } else if (item->format.tymed == TYMED_ISTREAM) {
            ComPtr<IStream> stream;
            auto result = CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf());
            if (FAILED(result)) return result;
            ULONG written = 0;
            result = stream->Write(item->bytes.data(), static_cast<ULONG>(item->bytes.size()), &written);
            if (FAILED(result) || written != item->bytes.size()) return E_FAIL;
            LARGE_INTEGER end{};
            end.QuadPart = static_cast<LONGLONG>(item->stream_end.value_or(item->bytes.size()));
            if (FAILED(stream->Seek(end, STREAM_SEEK_SET, nullptr))) return E_FAIL;
            output->pstm = stream.Detach();
        } else if (item->format.tymed == TYMED_ISTORAGE) {
            ComPtr<ILockBytes> memory;
            ComPtr<IStorage> storage;
            auto result = CreateILockBytesOnHGlobal(nullptr, TRUE, memory.GetAddressOf());
            if (FAILED(result)) return result;
            result = StgCreateDocfileOnILockBytes(memory.Get(),
                STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, storage.GetAddressOf());
            if (FAILED(result)) return result;
            ComPtr<IStream> stream;
            result = storage->CreateStream(L"payload", STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE,
                0, 0, stream.GetAddressOf());
            if (FAILED(result)) return result;
            ULONG written = 0;
            result = stream->Write(item->bytes.data(), static_cast<ULONG>(item->bytes.size()), &written);
            if (FAILED(result) || written != item->bytes.size()) return E_FAIL;
            stream.Reset();
            if (FAILED(WriteClassStg(storage.Get(), kStorageClass))
                || FAILED(storage->Commit(STGC_DEFAULT))) return E_FAIL;
            output->pstg = storage.Detach();
        } else if (item->format.tymed == TYMED_ENHMF) {
            output->hEnhMetaFile = SetEnhMetaFileBits(static_cast<UINT>(item->bytes.size()), item->bytes.data());
            if (!output->hEnhMetaFile) return E_FAIL;
        } else if (item->format.tymed == TYMED_MFPICT) {
            METAFILEPICT picture{MM_ANISOTROPIC, 410, 230,
                SetMetaFileBitsEx(static_cast<UINT>(item->bytes.size()), item->bytes.data())};
            if (!picture.hMF) return E_FAIL;
            Bytes header(sizeof(picture));
            std::memcpy(header.data(), &picture, sizeof(picture));
            output->hMetaFilePict = new_global(header);
            if (!output->hMetaFilePict) { DeleteMetaFile(picture.hMF); return E_OUTOFMEMORY; }
        } else return DV_E_TYMED;
        output->tymed = item->format.tymed;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* output) override {
        if (output) output->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** enumerator) override {
        if (!enumerator) return E_POINTER;
        *enumerator = nullptr;
        if (enumeration_fails_) return E_NOTIMPL;
        if (direction != DATADIR_GET) return E_NOTIMPL;
        std::vector<FORMATETC> formats;
        for (const auto& item : formats_) formats.push_back(item.format);
        return SHCreateStdEnumFmtEtc(static_cast<UINT>(formats.size()), formats.data(), enumerator);
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

    unsigned requests = 0; // 来源实际接收到的取数次数，用于检查过滤发生在读取前。
private:
    ~FixtureDataObject() { if (destroyed_) *destroyed_ = true; }
    const FixtureFormat* find(const FORMATETC& request) const {
        if (request.ptd) return nullptr;
        for (const auto& item : formats_) {
            if (item.format.cfFormat == request.cfFormat && item.format.dwAspect == request.dwAspect
                && item.format.lindex == request.lindex && (item.format.tymed & request.tymed)) return &item;
        }
        return nullptr;
    }
    std::atomic<ULONG> references_{1}; // COM（组件对象模型）引用计数。
    std::vector<FixtureFormat> formats_; // 模拟来源声明的数据格式。
    bool* destroyed_ = nullptr; // 来源销毁标志，验证快照不继续持有来源对象。
    bool enumeration_fails_ = false; // 模拟不支持格式枚举的旧来源。
};

ComPtr<FixtureDataObject> source_object(std::vector<FixtureFormat> formats, bool* destroyed = nullptr,
    bool enumeration_fails = false) {
    ComPtr<FixtureDataObject> source;
    source.Attach(new FixtureDataObject(std::move(formats), destroyed, enumeration_fails));
    return source;
}

std::optional<smk::windows::ImageClipboardPayload> tiny_image() {
    return smk::windows::normalize_bgra_payload(2, 2, Bytes{
        10, 20, 30, 255, 40, 50, 60, 255, 70, 80, 90, 255, 100, 110, 120, 255});
}

ComPtr<IDataObject> image_fallback() {
    const auto image = tiny_image();
    return image ? smk::windows::create_image_data_object(*image) : ComPtr<IDataObject>{};
}

Bytes read_data(IDataObject* object, FORMATETC request) {
    Medium medium;
    return object && SUCCEEDED(object->GetData(&request, &medium.value)) ? medium_bytes(medium.value) : Bytes{};
}

void test_detached_formats() {
    // 验证全局内存、有效末尾流、结构化存储在来源释放后仍可独立回放。
    auto global = fixture(L"WPS Test Drawing Objects", TYMED_HGLOBAL, {1, 3, 5, 7});
    auto stream = fixture(L"Art::GVML ClipFormat", TYMED_ISTREAM, {2, 4, 6, 0xEE, 0xEE});
    stream.stream_end = 3;
    auto storage = fixture(L"Embed Source", TYMED_ISTORAGE, {9, 8, 7, 6, 5});
    bool destroyed = false;
    auto source = source_object({global, stream, storage}, &destroyed);
    const auto payload = smk::windows::capture_native_image_payload(source.Get());
    source.Reset();
    expect(destroyed, "snapshot does not retain the source IDataObject");
    expect(payload && payload->formats.size() == 3 && payload->sha256.size() == 64,
        "unknown drawing, stream and storage formats produce an independent fingerprinted snapshot");
    if (!payload) return;
    auto fallback = image_fallback();
    auto replay = smk::windows::create_native_image_data_object(payload, fallback.Get());
    expect(replay != nullptr, "native replay wraps the existing image fallback");
    if (!replay) return;
    expect(read_data(replay.Get(), global.format) == global.bytes,
        "unknown WPS-style registered format survives source destruction");
    expect(read_data(replay.Get(), stream.format) == Bytes({2, 4, 6}),
        "stream captures the valid payload rather than trailing allocation bytes");
    expect(read_data(replay.Get(), storage.format) == storage.bytes,
        "structured storage keeps its nested stream after source destruction");
    Medium stream_medium;
    expect(SUCCEEDED(replay->GetData(&stream.format, &stream_medium.value)), "stream can be requested repeatedly");
    ULARGE_INTEGER position{};
    expect(stream_medium.value.pstm && SUCCEEDED(stream_medium.value.pstm->Seek({}, STREAM_SEEK_CUR, &position))
        && position.QuadPart == 3, "OLE stream replay positions the cursor at the valid payload end");
    Medium storage_medium;
    const auto storage_status = replay->GetData(&storage.format, &storage_medium.value);
    CLSID actual_class{};
    expect(SUCCEEDED(storage_status) && SUCCEEDED(ReadClassStg(storage_medium.value.pstg, &actual_class))
        && IsEqualCLSID(actual_class, kStorageClass), "storage replay preserves the object class identifier");
    Medium first;
    Medium second;
    const auto first_status = replay->GetData(&global.format, &first.value);
    const auto second_status = replay->GetData(&global.format, &second.value);
    expect(SUCCEEDED(first_status) && SUCCEEDED(second_status) && first.value.hGlobal != second.value.hGlobal,
        "each GetData request receives a new independently owned global memory handle");
    if (SUCCEEDED(first_status)) {
        auto* memory = static_cast<std::uint8_t*>(GlobalLock(first.value.hGlobal));
        if (memory) { memory[0] = 0xFF; GlobalUnlock(first.value.hGlobal); }
    }
    expect(read_data(replay.Get(), global.format) == global.bytes,
        "mutating a returned medium cannot change future replays");

    ComPtr<IEnumFORMATETC> enumerator;
    expect(SUCCEEDED(replay->EnumFormatEtc(DATADIR_GET, enumerator.GetAddressOf())),
        "replay enumerates original formats and compatible image fallbacks");
    FORMATETC first_format{};
    ULONG fetched = 0;
    expect(enumerator && enumerator->Next(1, &first_format, &fetched) == S_OK
        && first_format.cfFormat == global.format.cfFormat, "original object format is enumerated before image fallbacks");
    if (first_format.ptd) CoTaskMemFree(first_format.ptd);
    FORMATETC dib{CF_DIBV5, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    expect(!read_data(replay.Get(), dib).empty(), "DIBV5 bitmap fallback remains available beside native objects");
    FORMATETC history{static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"CanIncludeInClipboardHistory")),
        nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    const auto history_bytes = read_data(replay.Get(), history);
    expect(history_bytes.size() >= sizeof(DWORD) && std::all_of(history_bytes.begin(), history_bytes.end(),
        [](std::uint8_t value) { return value == 0; }), "native replay keeps the clipboard history opt-out false");
}

void test_exact_requests_and_get_data_here() {
    // 精确匹配格式、视图、子项和介质；不能把同名的不同表示相互覆盖。
    auto global = fixture(L"WPS Test Indexed Shapes", TYMED_HGLOBAL, {11, 12, 13}, 2);
    auto stream = fixture(L"WPS Test Indexed Shapes", TYMED_ISTREAM, {21, 22, 23, 24}, 2);
    auto source = source_object({global, stream});
    const auto payload = smk::windows::capture_native_image_payload(source.Get());
    auto fallback = image_fallback();
    auto replay = smk::windows::create_native_image_data_object(payload, fallback.Get());
    expect(payload && payload->formats.size() == 2 && replay,
        "same named format retains separate global-memory and stream payloads");
    if (!replay) return;
    expect(read_data(replay.Get(), global.format) == global.bytes && read_data(replay.Get(), stream.format) == stream.bytes,
        "requests select the correct representation for the requested medium");
    ComPtr<IEnumFORMATETC> enumerator;
    unsigned native_count = 0;
    DWORD advertised_media = 0;
    if (SUCCEEDED(replay->EnumFormatEtc(DATADIR_GET, enumerator.GetAddressOf()))) {
        FORMATETC item{};
        while (enumerator->Next(1, &item, nullptr) == S_OK) {
            if (item.cfFormat == global.format.cfFormat && item.lindex == 2) {
                ++native_count; advertised_media = item.tymed;
            }
            if (item.ptd) CoTaskMemFree(item.ptd);
        }
    }
    expect(native_count == 1 && (advertised_media & (TYMED_HGLOBAL | TYMED_ISTREAM))
        == (TYMED_HGLOBAL | TYMED_ISTREAM), "enumeration combines supported media for one exact format tuple");
    auto wrong = stream.format;
    wrong.lindex = -1;
    expect(FAILED(replay->QueryGetData(&wrong)), "a different sub-item index is not advertised");
    wrong = stream.format; wrong.dwAspect = DVASPECT_ICON;
    expect(FAILED(replay->QueryGetData(&wrong)), "a different view is not advertised");
    wrong = stream.format; wrong.tymed = TYMED_ISTORAGE;
    expect(FAILED(replay->QueryGetData(&wrong)), "a different storage medium is not advertised");

    Medium output_stream;
    output_stream.value.tymed = TYMED_ISTREAM;
    expect(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &output_stream.value.pstm)),
        "caller-owned destination stream is created");
    expect(SUCCEEDED(replay->GetDataHere(&stream.format, &output_stream.value))
        && medium_bytes(output_stream.value) == stream.bytes, "GetDataHere writes into the caller-owned stream");
    Medium output_global;
    output_global.value.tymed = TYMED_HGLOBAL;
    output_global.value.hGlobal = new_global({}, 8);
    const auto global_status = replay->GetDataHere(&global.format, &output_global.value);
    const auto global_result = medium_bytes(output_global.value);
    expect(SUCCEEDED(global_status) && global_result.size() >= global.bytes.size()
        && std::equal(global.bytes.begin(), global.bytes.end(), global_result.begin()),
        "GetDataHere writes bytes into a sufficiently sized caller-owned global memory buffer");
    Medium short_global;
    short_global.value.tymed = TYMED_HGLOBAL;
    short_global.value.hGlobal = new_global({}, 1);
    expect(FAILED(replay->GetDataHere(&global.format, &short_global.value)),
        "GetDataHere rejects a destination global memory block smaller than the payload");

    auto storage = fixture(L"WPS Test Indexed Storage", TYMED_ISTORAGE, {31, 32, 33});
    auto storage_source = source_object({storage});
    auto storage_payload = smk::windows::capture_native_image_payload(storage_source.Get());
    auto storage_replay = smk::windows::create_native_image_data_object(storage_payload, fallback.Get());
    Medium destination;
    destination.value.tymed = TYMED_ISTORAGE;
    ComPtr<ILockBytes> bytes;
    auto result = CreateILockBytesOnHGlobal(nullptr, TRUE, bytes.GetAddressOf());
    if (SUCCEEDED(result)) result = StgCreateDocfileOnILockBytes(bytes.Get(),
        STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, &destination.value.pstg);
    expect(SUCCEEDED(result) && storage_replay
        && SUCCEEDED(storage_replay->GetDataHere(&storage.format, &destination.value))
        && medium_bytes(destination.value) == storage.bytes, "GetDataHere copies nested streams into caller-owned storage");
}

void test_filter_and_limits() {
    // 传输控制、链接和指针格式不可作为独立对象历史回放，单项失败也不能丢掉其余对象。
    const auto control = fixture(L"Ole Private Data", TYMED_HGLOBAL, {1, 2, 3});
    const auto history = fixture(L"CanIncludeInClipboardHistory", TYMED_HGLOBAL, {1, 0, 0, 0});
    const auto link = fixture(L"Link Source", TYMED_HGLOBAL, {4, 5, 6});
    FixtureFormat private_handle{{CF_PRIVATEFIRST, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}, {1, 2, 3}};
    const auto file_medium = fixture(L"WPS Test File Medium", TYMED_FILE, {4, 5, 6});
    auto controls = source_object({control, history, link, private_handle, file_medium});
    expect(!smk::windows::capture_native_image_payload(controls.Get()) && controls->requests == 0,
        "transient controls, private handles, source links and file media are skipped before reading");

    auto failed = fixture(L"WPS Test Unavailable Object", TYMED_ISTREAM, {1, 2, 3}); failed.fail = true;
    const auto large = fixture(L"WPS Test Oversized Object", TYMED_HGLOBAL, Bytes(64, 0xCC));
    const auto small_record = fixture(L"WPS Test Small Object", TYMED_HGLOBAL, {5, 6, 7, 8});
    auto source = source_object({failed, large, small_record});
    smk::windows::NativeClipboardCaptureLimits limits;
    std::stop_source cancelled;
    cancelled.request_stop();
    limits.cancellation = cancelled.get_token();
    expect(!smk::windows::capture_native_image_payload(source.Get(), limits) && source->requests == 0,
        "已取消的捕获不再向来源请求原始格式");
    limits.cancellation = {};
    limits.max_format_bytes = 8;
    limits.max_total_bytes = 8;
    const auto payload = smk::windows::capture_native_image_payload(source.Get(), limits);
    expect(payload && payload->formats.size() == 1 && payload->formats[0].bytes == small_record.bytes,
        "a failed format and an oversized format do not prevent retaining a later usable object");

    auto another = small_record; another.format.cfFormat = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"WPS Test Second Object"));
    auto multiple = source_object({small_record, another});
    limits.max_format_bytes = 8; limits.max_total_bytes = 5;
    const auto limited_total = smk::windows::capture_native_image_payload(multiple.Get(), limits);
    expect(limited_total && limited_total->formats.size() == 1 && limited_total->total_bytes == 4,
        "aggregate bytes remain within the capture budget");
    limits.max_total_bytes = 1024; limits.max_formats = 1;
    const auto limited_count = smk::windows::capture_native_image_payload(multiple.Get(), limits);
    expect(limited_count && limited_count->formats.size() == 1, "retained-format count respects the configured limit");
    auto enumeration = source_object({control, small_record});
    limits.max_formats = 32; limits.max_enumerated_formats = 1;
    expect(!smk::windows::capture_native_image_payload(enumeration.Get(), limits),
        "enumeration budget bounds skipped formats as well as retained formats");
    auto legacy = source_object({small_record}, nullptr, true);
    expect(!smk::windows::capture_native_image_payload(legacy.Get()),
        "a source without format enumeration returns no native snapshot instead of failing image capture");
    expect(!smk::windows::capture_native_image_payload(nullptr), "null source safely returns no native snapshot");
    auto fallback = image_fallback();
    auto only_fallback = smk::windows::create_native_image_data_object({}, fallback.Get());
    FORMATETC dib{CF_DIB, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    expect(only_fallback && !read_data(only_fallback.Get(), dib).empty(), "missing native data leaves the bitmap fallback usable");

    // 结构化存储复制自身会分配扇区，必须受有界字节存储约束，失败后继续后续格式。
    auto storage = fixture(L"WPS Test Oversized Storage", TYMED_ISTORAGE, Bytes(4096, 0x55));
    auto bounded_storage = source_object({storage, small_record});
    limits = {}; limits.max_format_bytes = 128; limits.max_total_bytes = 256;
    const auto storage_result = smk::windows::capture_native_image_payload(bounded_storage.Get(), limits);
    expect(storage_result && storage_result->formats.size() == 1 && storage_result->formats[0].bytes == small_record.bytes,
        "oversized structured storage is bounded and later usable data is retained");
}

void test_fingerprints() {
    // 同一缩略图可能对应不同原始对象，摘要必须覆盖对象字节和请求元数据。
    auto first = fixture(L"WPS Test Same Preview", TYMED_HGLOBAL, {1, 2, 3});
    auto second = first; second.bytes = {1, 2, 4};
    auto a = source_object({first}); auto b = source_object({second}); auto same = source_object({first});
    const auto one = smk::windows::capture_native_image_payload(a.Get());
    const auto two = smk::windows::capture_native_image_payload(b.Get());
    const auto identical = smk::windows::capture_native_image_payload(same.Get());
    expect(one && two && identical && one->sha256 != two->sha256 && one->sha256 == identical->sha256,
        "fingerprints distinguish object bytes while remaining stable for identical captures");
    second = first; second.format.lindex = 3;
    auto indexed = source_object({second});
    const auto indexed_payload = smk::windows::capture_native_image_payload(indexed.Get());
    expect(one && indexed_payload && one->sha256 != indexed_payload->sha256,
        "fingerprints include sub-item metadata rather than only payload bytes");
}

void test_metafiles() {
    // 图元文件句柄不可浅拷贝；必须保存图元字节及传统图元的映射参数。
    HDC enhanced_dc = CreateEnhMetaFileW(nullptr, nullptr, nullptr, L"Native clipboard test\0Synthetic drawing\0\0");
    if (enhanced_dc) Rectangle(enhanced_dc, 1, 2, 41, 23);
    HENHMETAFILE enhanced = enhanced_dc ? CloseEnhMetaFile(enhanced_dc) : nullptr;
    Bytes emf(enhanced ? GetEnhMetaFileBits(enhanced, 0, nullptr) : 0);
    if (enhanced && !emf.empty()) GetEnhMetaFileBits(enhanced, static_cast<UINT>(emf.size()), emf.data());
    if (enhanced) DeleteEnhMetaFile(enhanced);
    HDC classic_dc = CreateMetaFileW(nullptr);
    if (classic_dc) Rectangle(classic_dc, 1, 2, 41, 23);
    HMETAFILE classic = classic_dc ? CloseMetaFile(classic_dc) : nullptr;
    Bytes wmf(classic ? GetMetaFileBitsEx(classic, 0, nullptr) : 0);
    if (classic && !wmf.empty()) GetMetaFileBitsEx(classic, static_cast<UINT>(wmf.size()), wmf.data());
    if (classic) DeleteMetaFile(classic);
    expect(!emf.empty() && !wmf.empty(), "synthetic enhanced and classic metafiles can be created");
    if (emf.empty() || wmf.empty()) return;
    FixtureFormat enhanced_format{{CF_ENHMETAFILE, nullptr, DVASPECT_CONTENT, -1, TYMED_ENHMF}, emf};
    FixtureFormat classic_format{{CF_METAFILEPICT, nullptr, DVASPECT_CONTENT, -1, TYMED_MFPICT}, wmf};
    auto source = source_object({enhanced_format, classic_format});
    const auto payload = smk::windows::capture_native_image_payload(source.Get());
    source.Reset();
    auto fallback = image_fallback();
    auto replay = smk::windows::create_native_image_data_object(payload, fallback.Get());
    expect(payload && payload->formats.size() == 2 && replay, "both metafile media are retained as independent bytes");
    if (!replay) return;
    expect(read_data(replay.Get(), enhanced_format.format) == emf && read_data(replay.Get(), classic_format.format) == wmf,
        "metafile replay recreates handles with unchanged drawing bytes");
    Medium medium;
    if (SUCCEEDED(replay->GetData(&classic_format.format, &medium.value))) {
        const auto* picture = static_cast<METAFILEPICT*>(GlobalLock(medium.value.hMetaFilePict));
        expect(picture && picture->mm == MM_ANISOTROPIC && picture->xExt == 410 && picture->yExt == 230,
            "classic metafile mapping and extents survive replay");
        if (picture) GlobalUnlock(medium.value.hMetaFilePict);
    } else expect(false, "classic metafile can be read again");
}

void test_capture_and_replay_integration() {
    // 走真实历史条目捕获与回放入口，确保新模块已接线而非仅单独实现。
    const auto image = tiny_image();
    expect(image.has_value(), "integration sample image is encoded");
    if (!image) return;
    const auto objects = fixture(L"WPS Test Integration Shapes", TYMED_ISTREAM, {0x50, 0x4B, 7, 9, 11});
    const auto png = fixture(L"PNG", TYMED_HGLOBAL, image->png);
    const auto html = fixture(L"HTML Format", TYMED_HGLOBAL, {'<', 'i', 'm', 'g', '>', 0});
    auto source = source_object({objects, png, html});
    const auto entry = smk::windows::ClipboardService::create_entry_from_data_object(source.Get(), true);
    source.Reset();
    expect(entry && entry->is_image_content && entry->has_image() && entry->native_image_payload,
        "runtime image capture retains the image preview and original object data together");
    if (!entry) return;
    const auto owners = entry->image_png_bytes.use_count();
    auto replay = smk::windows::create_clipboard_data_object(*entry, smk::core::PasteMode::formatted);
    expect(entry->normalized_image && entry->image_png_bytes.use_count() == owners + 1,
        "图片回放复用已经校验过的无损图片，不再重新编码");
    expect(replay && read_data(replay.Get(), objects.format) == objects.bytes,
        "history replay exposes original drawing data after its source is gone");
    FORMATETC dib{CF_DIBV5, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    expect(replay && !read_data(replay.Get(), dib).empty(), "history replay also retains its ordinary bitmap fallback");
    auto disabled_source = source_object({objects, png, html});
    const auto disabled = smk::windows::ClipboardService::create_entry_from_data_object(disabled_source.Get(), false);
    expect(disabled && !disabled->has_image() && !disabled->native_image_payload,
        "disabled image capture does not retain original drawing objects");
    auto legacy_source = source_object({objects, png, html}, nullptr, true);
    const auto legacy_entry = smk::windows::ClipboardService::create_entry_from_data_object(legacy_source.Get(), true);
    expect(legacy_entry && legacy_entry->has_image() && !legacy_entry->native_image_payload,
        "legacy source without enumeration still captures an ordinary image");
}
} // namespace

int main() {
    if (FAILED(OleInitialize(nullptr))) return EXIT_FAILURE;
    test_detached_formats();
    test_exact_requests_and_get_data_here();
    test_filter_and_limits();
    test_fingerprints();
    test_metafiles();
    test_capture_and_replay_integration();
    OleUninitialize();
    if (!failures) std::cout << "Native clipboard payload tests passed.\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
