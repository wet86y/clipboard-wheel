#include "platform/windows/NativeClipboardPayload.h"

#include "platform/windows/DiagnosticLog.h"

#include <bcrypt.h>
#include <ole2.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <limits>
#include <new>
#include <optional>
#include <string_view>
#include <utility>

namespace smk::windows {
namespace {

using Microsoft::WRL::ComPtr;
using smk::core::ClipboardNativeFormat;
using smk::core::ClipboardNativePayload;

constexpr CLIPFORMAT kRegisteredFormatMinimum = 0xC000;
constexpr HRESULT kCaptureTimeout = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
constexpr std::array<DWORD, 5> kSupportedMedia{
    TYMED_HGLOBAL, TYMED_ISTREAM, TYMED_ISTORAGE, TYMED_ENHMF, TYMED_MFPICT};

struct CaptureDeadline {
    ULONGLONG start = GetTickCount64(); // 开始捕获时的系统计时值。
    std::uint32_t duration_ms; // 允许继续发起请求的时长预算。

    std::stop_token cancellation; // 由后台捕获任务传递。
    [[nodiscard]] bool expired() const noexcept {
        return cancellation.stop_requested() || GetTickCount64() - start >= duration_ms;
    }
};

struct OwnedMedium {
    STGMEDIUM value{}; // 析构时归还给对象链接与嵌入接口的传输介质。
    ~OwnedMedium() { ReleaseStgMedium(&value); }
};

bool equal_name(std::wstring_view left, std::wstring_view right) noexcept {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
        right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool excluded_registered_format(std::wstring_view name) noexcept {
    constexpr std::wstring_view excluded[]{
        L"PNG", L"image/png", L"JFIF", L"JPEG", L"JPG", L"image/jpeg", L"image/jpg", L"GIF", L"image/gif",
        L"BMP", L"image/bmp", L"Bitmap", L"image/x-ms-bmp", L"TIFF", L"image/tiff", L"WebP", L"image/webp",
        L"image/avif", L"image/heif", L"image/heic", L"HTML Format", L"Rich Text Format", L"Rich Text Format Without Objects",
        L"Rich Text Format As Text", L"Csv", L"Text", L"Unicode Text", L"UnicodeText", L"TSV", L"XML Spreadsheet",
        L"Biff5", L"Biff8", L"Biff12", L"Excel 2007 Binary Format", L"SYLK", L"DIF", L"Text (Tab Delimited)",
        L"Hyperlink", L"Hyperlink Format", L"Link", L"FileContents", L"FileDrop", L"CF_HDROP", L"Shell IDList Array",
        L"Shell Object Offsets", L"Shell URL",
        L"Shell Clipboard DragDrop", L"MountedVolume", L"PrinterFriendlyName", L"Net Resource", L"File Attributes Array",
        L"FileNameMap", L"FileNameMapW", L"InShellDragLoop", L"Preferred DropEffect", L"Performed DropEffect",
        L"Logical Performed DropEffect", L"Paste Succeeded", L"TargetCLSID", L"DragContext", L"DragImageBits",
        L"DragWindow", L"DropDescription", L"IsShowingLayered", L"IsShowingText", L"UsingDefaultDragImage",
        L"OwnerLink", L"Owner Link", L"ObjectLink", L"Object Link", L"OleLink", L"Link Source", L"Link Source Descriptor",
        L"DataObject", L"Data Object",
        L"Ole Private Data", L"OleClipboardPersistOnFlush", L"ObjectLink Descriptor", L"Clipboard Viewer Ignore",
        L"CanIncludeInClipboardHistory", L"CanUploadToCloudClipboard", L"ExcludeClipboardContentFromMonitorProcessing",
        L"ClipboardOwner", L"Clipboard Owner", L"Pointer", L"Object Pointer", L"Window Handle"};
    if (std::any_of(std::begin(excluded), std::end(excluded),
            [&](std::wstring_view entry) { return equal_name(name, entry); })) return true;
    constexpr std::wstring_view excluded_prefixes[]{L"text/", L"FileGroupDescriptor", L"FileName", L"UniformResourceLocator"};
    return std::any_of(std::begin(excluded_prefixes), std::end(excluded_prefixes), [&](std::wstring_view prefix) {
        return name.size() >= prefix.size() && equal_name(name.substr(0, prefix.size()), prefix);
    });
}

std::wstring native_format_name(CLIPFORMAT id) {
    if (id == CF_ENHMETAFILE) return L"CF_ENHMETAFILE";
    if (id == CF_METAFILEPICT) return L"CF_METAFILEPICT";
    if (id < kRegisteredFormatMinimum) return {};
    std::array<wchar_t, 256> name{};
    const int count = GetClipboardFormatNameW(id, name.data(), static_cast<int>(name.size()));
    if (!count || excluded_registered_format(std::wstring_view(name.data(), count))) return {};
    return {name.data(), static_cast<std::size_t>(count)};
}

bool accepts_medium(CLIPFORMAT format, DWORD medium) noexcept {
    if (format == CF_ENHMETAFILE) return medium == TYMED_ENHMF;
    if (format == CF_METAFILEPICT) return medium == TYMED_MFPICT;
    return format >= kRegisteredFormatMinimum;
}

void resize_bounded(std::vector<std::uint8_t>& bytes, std::size_t size, std::size_t limit) {
    if (size > bytes.capacity()) {
        const auto capacity = bytes.capacity();
        const auto growth = capacity + std::min(capacity, limit - capacity);
        bytes.reserve(std::max(size, growth));
    }
    bytes.resize(size);
}

class BoundedLockBytes final : public ILockBytes {
public:
    BoundedLockBytes(std::size_t limit, CaptureDeadline deadline) noexcept : limit_(limit), deadline_(deadline) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != IID_IUnknown && iid != IID_ILockBytes) return E_NOINTERFACE;
        *object = static_cast<ILockBytes*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE ReadAt(ULARGE_INTEGER offset, void* output, ULONG count, ULONG* read) override {
        if (read) *read = 0;
        if (deadline_.expired()) return kCaptureTimeout;
        if (count == 0) return S_OK;
        if (!output) return STG_E_INVALIDPOINTER;
        if (offset.QuadPart >= bytes_.size()) return S_FALSE;
        const auto start = static_cast<std::size_t>(offset.QuadPart);
        const auto available = std::min<std::size_t>(count, bytes_.size() - start);
        std::memcpy(output, bytes_.data() + start, available);
        if (read) *read = static_cast<ULONG>(available);
        return available == count ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE WriteAt(ULARGE_INTEGER offset, const void* input, ULONG count, ULONG* written) override {
        if (written) *written = 0;
        if (deadline_.expired()) return kCaptureTimeout;
        if (!count) return S_OK;
        if (!input) return STG_E_INVALIDPOINTER;
        if (offset.QuadPart > limit_ || count > limit_ - static_cast<std::size_t>(offset.QuadPart)) {
            limit_exceeded_ = true;
            return STG_E_MEDIUMFULL;
        }
        const auto start = static_cast<std::size_t>(offset.QuadPart);
        if (start + count > bytes_.size()) {
            const auto status = resize(start + count);
            if (FAILED(status)) return status;
        }
        std::memcpy(bytes_.data() + start, input, count);
        if (written) *written = count;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Flush() override { return deadline_.expired() ? kCaptureTimeout : S_OK; }

    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER size) override {
        if (deadline_.expired()) return kCaptureTimeout;
        if (size.QuadPart > limit_) {
            limit_exceeded_ = true;
            return STG_E_MEDIUMFULL;
        }
        return resize(static_cast<std::size_t>(size.QuadPart));
    }

    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }

    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD) override {
        if (!stat) return STG_E_INVALIDPOINTER;
        if (deadline_.expired()) return kCaptureTimeout;
        *stat = {};
        stat->type = STGTY_LOCKBYTES;
        stat->cbSize.QuadPart = bytes_.size();
        stat->grfMode = STGM_READWRITE | STGM_SHARE_EXCLUSIVE;
        return S_OK;
    }

    [[nodiscard]] bool limit_exceeded() const noexcept { return limit_exceeded_; }
    [[nodiscard]] std::vector<std::uint8_t> take_bytes() noexcept { return std::move(bytes_); }

private:
    HRESULT resize(std::size_t size) noexcept {
        try {
            resize_bounded(bytes_, size, limit_);
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    std::atomic<ULONG> references_{1}; // 组件接口的引用计数。
    std::vector<std::uint8_t> bytes_; // 归本对象所有的复合文件内容。
    std::size_t limit_; // 允许复合文件占用的字节上限。
    CaptureDeadline deadline_; // 复合文件读写共用的捕获时限。
    bool limit_exceeded_ = false; // 记录存储层遇到的越界分配请求。
};

bool capture_global(HGLOBAL memory, ClipboardNativeFormat& item, std::size_t limit) {
    const auto size = memory ? GlobalSize(memory) : 0;
    if (!size || size > limit) return false;
    item.bytes.resize(size);
    const auto* data = GlobalLock(memory);
    if (!data) return false;
    std::memcpy(item.bytes.data(), data, size);
    GlobalUnlock(memory);
    return true;
}

bool capture_stream(IStream* stream, ClipboardNativeFormat& item, std::size_t limit, CaptureDeadline deadline) {
    if (!stream) return false;
    ULARGE_INTEGER end{};
    if (FAILED(stream->Seek({}, STREAM_SEEK_CUR, &end)) || end.QuadPart > limit || deadline.expired() ||
        FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr))) return false;
    std::array<std::uint8_t, 64U * 1024U> buffer;
    while (!deadline.expired()) {
        // GetData 返回流的游标通常位于有效数据末尾。对返回零的实现读取至流末尾。
        const auto remaining = end.QuadPart ? end.QuadPart - item.bytes.size() : buffer.size();
        if (!remaining) return true;
        const auto requested = static_cast<ULONG>(std::min<ULONGLONG>(remaining, buffer.size()));
        ULONG received = 0;
        const auto status = stream->Read(buffer.data(), requested, &received);
        const auto start = item.bytes.size();
        if (FAILED(status) || received > requested || received > limit - start || deadline.expired()) return false;
        if (received) {
            resize_bounded(item.bytes, start + received, limit);
            std::memcpy(item.bytes.data() + start, buffer.data(), received);
        }
        if (status == S_FALSE || !received) return !end.QuadPart || item.bytes.size() == end.QuadPart;
    }
    return false;
}

HRESULT copy_storage_contents(IStorage* source, IStorage* destination,
    const CaptureDeadline* deadline = nullptr) noexcept {
    HRESULT status = source->CopyTo(0, nullptr, nullptr, destination);
    if (FAILED(status)) return status;
    if (deadline && deadline->expired()) return kCaptureTimeout;
    STATSTG stat{};
    if (FAILED(source->Stat(&stat, STATFLAG_NONAME))) return status;
    if (deadline && deadline->expired()) return kCaptureTimeout;
    if (stat.clsid != CLSID_NULL) {
        status = destination->SetClass(stat.clsid);
        if (FAILED(status)) return status;
    }
    if (stat.grfStateBits) status = destination->SetStateBits(stat.grfStateBits, ~DWORD{0});
    return status;
}

bool capture_storage(IDataObject* source, FORMATETC& request, IStorage* storage, ClipboardNativeFormat& item,
    std::size_t limit, CaptureDeadline deadline) {
    ComPtr<BoundedLockBytes> memory;
    memory.Attach(new BoundedLockBytes(limit, deadline));
    ComPtr<IStorage> destination;
    auto status = StgCreateDocfileOnILockBytes(memory.Get(), STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE,
        0, destination.GetAddressOf());
    if (FAILED(status) || deadline.expired()) return false;
    if (storage) {
        status = copy_storage_contents(storage, destination.Get(), &deadline);
    } else {
        STGMEDIUM own{};
        own.tymed = TYMED_ISTORAGE;
        own.pstg = destination.Get();
        status = source->GetDataHere(&request, &own);
    }
    if (FAILED(status) || deadline.expired() || FAILED(destination->Commit(STGC_DEFAULT))) return false;
    destination.Reset();
    if (memory->limit_exceeded() || deadline.expired()) return false;
    item.bytes = memory->take_bytes();
    return !item.bytes.empty();
}

bool capture_metafile(const STGMEDIUM& medium, ClipboardNativeFormat& item, std::size_t limit) {
    if (medium.tymed == TYMED_ENHMF) {
        if (!medium.hEnhMetaFile) return false;
        const auto size = GetEnhMetaFileBits(medium.hEnhMetaFile, 0, nullptr);
        if (!size || size > limit) return false;
        item.bytes.resize(size);
        return GetEnhMetaFileBits(medium.hEnhMetaFile, size, item.bytes.data()) == size;
    }
    if (!medium.hMetaFilePict || GlobalSize(medium.hMetaFilePict) < sizeof(METAFILEPICT)) return false;
    const auto* info = static_cast<const METAFILEPICT*>(GlobalLock(medium.hMetaFilePict));
    if (!info) return false;
    const METAFILEPICT picture = *info;
    GlobalUnlock(medium.hMetaFilePict);
    if (!picture.hMF) return false;
    const auto size = GetMetaFileBitsEx(picture.hMF, 0, nullptr);
    if (!size || size > limit) return false;
    item.mapping_mode = picture.mm;
    item.x_extent = picture.xExt;
    item.y_extent = picture.yExt;
    item.bytes.resize(size);
    return GetMetaFileBitsEx(picture.hMF, size, item.bytes.data()) == size;
}

bool capture_format(IDataObject* source, FORMATETC request, ClipboardNativeFormat& item,
    std::size_t limit, CaptureDeadline deadline) {
    OwnedMedium medium;
    const auto result = source->GetData(&request, &medium.value);
    if (deadline.expired()) return false;
    if (request.tymed == TYMED_ISTORAGE) {
        auto* storage = SUCCEEDED(result) && medium.value.tymed == TYMED_ISTORAGE ? medium.value.pstg : nullptr;
        return capture_storage(source, request, storage, item, limit, deadline);
    }
    if (FAILED(result) || medium.value.tymed != request.tymed) return false;
    if (request.tymed == TYMED_HGLOBAL) return capture_global(medium.value.hGlobal, item, limit);
    if (request.tymed == TYMED_ISTREAM) return capture_stream(medium.value.pstm, item, limit, deadline);
    return capture_metafile(medium.value, item, limit);
}

class PayloadHash {
public:
    PayloadHash() {
        if (BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0) {
            valid_ = BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, 0) >= 0;
        }
    }

    ~PayloadHash() {
        if (hash_) BCryptDestroyHash(hash_);
        if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
    }

    void add(const void* data, std::size_t size) noexcept {
        if (valid_ && size) {
            valid_ = size <= std::numeric_limits<ULONG>::max() && BCryptHashData(hash_,
                const_cast<PUCHAR>(static_cast<const unsigned char*>(data)), static_cast<ULONG>(size), 0) >= 0;
        }
    }

    template <typename Scalar> void add(Scalar value) noexcept { add(&value, sizeof(value)); }

    [[nodiscard]] std::wstring finish() {
        std::array<std::uint8_t, 32> digest{};
        if (!valid_ || BCryptFinishHash(hash_, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) return {};
        constexpr wchar_t digits[] = L"0123456789ABCDEF";
        std::wstring result;
        result.reserve(digest.size() * 2);
        for (const auto value : digest) {
            result.push_back(digits[value >> 4]);
            result.push_back(digits[value & 0x0F]);
        }
        return result;
    }

private:
    BCRYPT_ALG_HANDLE algorithm_ = nullptr; // 系统 SHA-256（安全散列算法）提供程序句柄。
    BCRYPT_HASH_HANDLE hash_ = nullptr; // 当前增量摘要的计算句柄。
    bool valid_ = false; // 前序初始化和累加操作都已成功。
};

std::wstring hash_payload(const ClipboardNativePayload& payload) {
    PayloadHash hash;
    hash.add(static_cast<std::uint64_t>(payload.formats.size()));
    for (const auto& item : payload.formats) {
        hash.add(item.format_id);
        hash.add(static_cast<std::uint64_t>(item.format_name.size()));
        hash.add(item.format_name.data(), item.format_name.size() * sizeof(wchar_t));
        hash.add(item.aspect);
        hash.add(item.index);
        hash.add(item.medium);
        hash.add(item.mapping_mode);
        hash.add(item.x_extent);
        hash.add(item.y_extent);
        hash.add(static_cast<std::uint64_t>(item.bytes.size()));
        hash.add(item.bytes.data(), item.bytes.size());
    }
    return hash.finish();
}

HGLOBAL allocate_global(const void* bytes, std::size_t size) noexcept {
    const auto memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!memory || !size) return memory;
    auto* target = GlobalLock(memory);
    if (!target) {
        GlobalFree(memory);
        return nullptr;
    }
    std::memcpy(target, bytes, size);
    GlobalUnlock(memory);
    return memory;
}

HRESULT restore_stream(HGLOBAL memory, std::size_t size, IStream** output) noexcept {
    ComPtr<IStream> stream;
    auto status = CreateStreamOnHGlobal(memory, TRUE, stream.GetAddressOf());
    if (FAILED(status)) {
        GlobalFree(memory);
        return status;
    }
    ULARGE_INTEGER count{};
    count.QuadPart = size;
    status = stream->SetSize(count);
    if (SUCCEEDED(status)) status = stream->Seek({}, STREAM_SEEK_END, nullptr);
    if (SUCCEEDED(status)) *output = stream.Detach();
    return status;
}

HRESULT restore_storage(HGLOBAL memory, IStorage** output) noexcept {
    ComPtr<ILockBytes> lock_bytes;
    const auto status = CreateILockBytesOnHGlobal(memory, TRUE, lock_bytes.GetAddressOf());
    if (FAILED(status)) {
        GlobalFree(memory);
        return status;
    }
    ComPtr<IStorage> storage;
    const auto open = StgOpenStorageOnILockBytes(lock_bytes.Get(), nullptr, STGM_READWRITE | STGM_SHARE_EXCLUSIVE,
        nullptr, 0, storage.GetAddressOf());
    if (SUCCEEDED(open)) *output = storage.Detach();
    return open;
}

HRESULT restore_metafile(const ClipboardNativeFormat& item, STGMEDIUM& medium) noexcept {
    const auto size = static_cast<UINT>(item.bytes.size());
    if (item.medium == TYMED_ENHMF) {
        medium.hEnhMetaFile = SetEnhMetaFileBits(size, item.bytes.data());
        return medium.hEnhMetaFile ? S_OK : DV_E_FORMATETC;
    }
    const auto metafile = SetMetaFileBitsEx(size, item.bytes.data());
    if (!metafile) return DV_E_FORMATETC;
    const METAFILEPICT picture{item.mapping_mode, item.x_extent, item.y_extent, metafile};
    medium.hMetaFilePict = allocate_global(&picture, sizeof(picture));
    if (medium.hMetaFilePict) return S_OK;
    DeleteMetaFile(metafile);
    return STG_E_MEDIUMFULL;
}

HRESULT restore_medium(const ClipboardNativeFormat& item, STGMEDIUM& output) noexcept {
    output = {};
    const auto size = item.bytes.size();
    HRESULT status = DV_E_TYMED;
    if (size > std::numeric_limits<ULONG>::max()) return STG_E_MEDIUMFULL;
    if (item.medium == TYMED_ENHMF || item.medium == TYMED_MFPICT) {
        status = restore_metafile(item, output);
    } else if (item.medium == TYMED_HGLOBAL || item.medium == TYMED_ISTREAM || item.medium == TYMED_ISTORAGE) {
        const auto memory = allocate_global(item.bytes.data(), size);
        if (!memory) return STG_E_MEDIUMFULL;
        if (item.medium == TYMED_ISTREAM) status = restore_stream(memory, size, &output.pstm);
        else if (item.medium == TYMED_ISTORAGE) status = restore_storage(memory, &output.pstg);
        else {
            output.hGlobal = memory;
            status = S_OK;
        }
    }
    if (SUCCEEDED(status)) output.tymed = item.medium;
    else output = {};
    return status;
}

HRESULT restore_in_place(const ClipboardNativeFormat& item, STGMEDIUM& output) noexcept {
    const auto size = item.bytes.size();
    if (size > std::numeric_limits<ULONG>::max()) return STG_E_MEDIUMFULL;
    if (item.medium == TYMED_HGLOBAL) {
        if (!output.hGlobal) return STG_E_INVALIDHANDLE;
        if (!size) return S_OK;
        if (GlobalSize(output.hGlobal) < size) return STG_E_MEDIUMFULL;
        auto* target = GlobalLock(output.hGlobal);
        if (!target) return STG_E_INVALIDHANDLE;
        std::memcpy(target, item.bytes.data(), size);
        GlobalUnlock(output.hGlobal);
        return S_OK;
    }
    if (item.medium == TYMED_ISTREAM && output.pstm) {
        if (!size) return S_OK;
        ULONG written = 0;
        const auto status = output.pstm->Write(item.bytes.data(), static_cast<ULONG>(size), &written);
        return SUCCEEDED(status) && written != size ? STG_E_MEDIUMFULL : status;
    }
    if (item.medium == TYMED_ISTORAGE && output.pstg) {
        OwnedMedium temporary;
        const auto status = restore_medium(item, temporary.value);
        if (FAILED(status)) return status;
        return copy_storage_contents(temporary.value.pstg, output.pstg);
    }
    return DV_E_TYMED;
}

bool same_format(const FORMATETC& left, const FORMATETC& right) noexcept {
    return left.cfFormat == right.cfFormat && left.dwAspect == right.dwAspect && left.lindex == right.lindex;
}

void offer_format(std::vector<FORMATETC>& formats, const FORMATETC& format) {
    const auto existing = std::find_if(formats.begin(), formats.end(),
        [&](const FORMATETC& current) { return same_format(current, format); });
    if (existing != formats.end()) existing->tymed |= format.tymed;
    else formats.push_back(format);
}

CLIPFORMAT replay_format_id(const ClipboardNativeFormat& item) noexcept {
    if (item.format_id == CF_ENHMETAFILE || item.format_id == CF_METAFILEPICT) {
        return static_cast<CLIPFORMAT>(item.format_id);
    }
    if (item.format_id < kRegisteredFormatMinimum || item.format_id > std::numeric_limits<CLIPFORMAT>::max() ||
        item.format_name.empty() || excluded_registered_format(item.format_name)) return 0;
    return static_cast<CLIPFORMAT>(RegisterClipboardFormatW(item.format_name.c_str()));
}

class NativeImageDataObject final : public IDataObject {
public:
    NativeImageDataObject(std::shared_ptr<const ClipboardNativePayload> payload, IDataObject* fallback)
        : payload_(std::move(payload)), fallback_(fallback) {
        for (const auto& item : payload_->formats) {
            const auto id = replay_format_id(item);
            if (!id || !accepts_medium(id, item.medium) ||
                std::find(kSupportedMedia.begin(), kSupportedMedia.end(), item.medium) == kSupportedMedia.end()) continue;
            const FORMATETC format{id, nullptr, item.aspect, item.index, item.medium};
            records_.push_back({format, &item});
            offer_format(formats_, format);
        }
        ComPtr<IEnumFORMATETC> fallback_formats;
        if (fallback_ && SUCCEEDED(fallback_->EnumFormatEtc(DATADIR_GET, fallback_formats.GetAddressOf())) && fallback_formats) {
            FORMATETC format{};
            while (fallback_formats->Next(1, &format, nullptr) == S_OK) {
                if (!format.ptd) {
                    offer_format(fallback_formats_, format);
                    offer_format(formats_, format);
                }
                CoTaskMemFree(format.ptd);
                format = {};
            }
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (iid != IID_IUnknown && iid != IID_IDataObject) return E_NOINTERFACE;
        *output = static_cast<IDataObject*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override {
        const auto count = --references_;
        if (!count) delete this;
        return count;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* output) override {
        if (!format || !output) return E_POINTER;
        *output = {};
        HRESULT status = DV_E_FORMATETC;
        if (!format->ptd) {
            for (const auto& record : records_) {
                if (!same_format(record.format, *format) || !(record.format.tymed & format->tymed)) continue;
                status = restore_medium(*record.data, *output);
                if (SUCCEEDED(status)) return status;
            }
        }
        if (offers_fallback(*format)) return fallback_->GetData(format, output);
        return status;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC* format, STGMEDIUM* output) override {
        if (!format || !output) return E_POINTER;
        if (!(format->tymed & output->tymed)) return DV_E_TYMED;
        if (!format->ptd) {
            for (const auto& record : records_) {
                if (same_format(record.format, *format) && record.format.tymed == output->tymed) {
                    return restore_in_place(*record.data, *output);
                }
            }
        }
        FORMATETC exact = *format;
        exact.tymed = output->tymed;
        return offers_fallback(exact) ? fallback_->GetDataHere(&exact, output) : DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
        if (!format) return E_POINTER;
        if (!format->ptd) {
            for (const auto& record : records_) {
                if (same_format(record.format, *format) && (record.format.tymed & format->tymed)) return S_OK;
            }
        }
        return offers_fallback(*format) ? fallback_->QueryGetData(format) : DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* output) override {
        if (!output) return E_POINTER;
        output->ptd = nullptr;
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (direction != DATADIR_GET) return E_NOTIMPL;
        return SHCreateStdEnumFmtEtc(static_cast<UINT>(formats_.size()), formats_.data(), output);
    }

    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    bool offers_fallback(const FORMATETC& requested) const noexcept {
        return fallback_ && !requested.ptd && std::any_of(fallback_formats_.begin(), fallback_formats_.end(),
            [&](const FORMATETC& offered) {
                return same_format(offered, requested) && (offered.tymed & requested.tymed);
            });
    }

    struct Record {
        FORMATETC format; // 重注册后的剪贴板格式、视图、子项和介质。
        const ClipboardNativeFormat* data; // 指向本对象持有的不可变载荷。
    };

    std::atomic<ULONG> references_{1}; // 组件接口的引用计数。
    std::shared_ptr<const ClipboardNativePayload> payload_; // 独立拥有的来源格式持久副本。
    ComPtr<IDataObject> fallback_; // 项目创建的位图及历史排除标记数据对象。
    std::vector<Record> records_; // 按来源顺序查找的单介质格式记录。
    std::vector<FORMATETC> formats_; // 对外枚举的格式列表，包含合并后的介质掩码。
    std::vector<FORMATETC> fallback_formats_; // 回退对象实际声明的精确格式元组。
};

} // namespace

std::shared_ptr<const ClipboardNativePayload> capture_native_image_payload(
    IDataObject* source, const NativeClipboardCaptureLimits& limits) {
    if (!source || !limits.max_enumerated_formats || !limits.max_format_bytes || !limits.max_total_bytes ||
        !limits.max_formats || !limits.max_duration_ms) return {};
    const CaptureDeadline deadline{.duration_ms = limits.max_duration_ms, .cancellation = limits.cancellation};
    if (deadline.expired()) return {};
    ComPtr<IEnumFORMATETC> enumerator;
    if (FAILED(source->EnumFormatEtc(DATADIR_GET, enumerator.GetAddressOf())) || !enumerator) return {};

    std::shared_ptr<ClipboardNativePayload> payload;
    try {
        payload = std::make_shared<ClipboardNativePayload>();
    } catch (const std::bad_alloc&) {
        return {};
    }
    for (std::size_t number = 0; number < limits.max_enumerated_formats && !deadline.expired() &&
        payload->formats.size() < limits.max_formats && payload->total_bytes < limits.max_total_bytes; ++number) {
        FORMATETC format{};
        const auto status = enumerator->Next(1, &format, nullptr);
        const bool has_device = format.ptd != nullptr;
        CoTaskMemFree(format.ptd);
        format.ptd = nullptr;
        if (status != S_OK || deadline.expired()) break;
        if (has_device) continue;

        std::wstring name;
        try {
            name = native_format_name(format.cfFormat);
        } catch (const std::bad_alloc&) {
            continue;
        }
        if (name.empty()) continue;
        for (const auto medium : kSupportedMedia) {
            if (deadline.expired() || payload->formats.size() >= limits.max_formats ||
                payload->total_bytes >= limits.max_total_bytes) break;
            if (!(format.tymed & medium) || !accepts_medium(format.cfFormat, medium)) continue;
            if (std::any_of(payload->formats.begin(), payload->formats.end(), [&](const ClipboardNativeFormat& item) {
                    return item.format_id == format.cfFormat && item.aspect == format.dwAspect &&
                        item.index == format.lindex && item.medium == medium;
                })) continue;
            const auto limit = std::min({limits.max_format_bytes, limits.max_total_bytes - payload->total_bytes,
                static_cast<std::size_t>(std::numeric_limits<ULONG>::max())});
            FORMATETC request = format;
            request.tymed = medium;
            try {
                ClipboardNativeFormat item;
                item.format_id = format.cfFormat;
                item.format_name = name;
                item.aspect = format.dwAspect;
                item.index = format.lindex;
                item.medium = medium;
                if (capture_format(source, request, item, limit, deadline) && !deadline.expired()) {
                    payload->formats.push_back(std::move(item));
                    payload->total_bytes += payload->formats.back().bytes.size();
                }
            } catch (const std::bad_alloc&) {
                continue;
            }
        }
    }

    if (limits.cancellation.stop_requested() || payload->formats.empty()) return {};
    try {
        payload->sha256 = hash_payload(*payload);
    } catch (const std::bad_alloc&) {
        return {};
    }
    if (payload->sha256.empty()) return {};
    SMK_DIAGNOSTIC_EVENT("clipboard.native_image_capture", std::format(L"formats={} bytes={} budget_expired={}",
        payload->formats.size(), payload->total_bytes, deadline.expired()));
    return payload;
}

ComPtr<IDataObject> create_native_image_data_object(
    std::shared_ptr<const ClipboardNativePayload> payload, IDataObject* image_fallback) {
    try {
        if (payload && !payload->formats.empty()) {
            ComPtr<IDataObject> wrapped;
            wrapped.Attach(new NativeImageDataObject(std::move(payload), image_fallback));
            return wrapped;
        }
    } catch (const std::bad_alloc&) {
        // 内存不足时继续尝试现有位图回退。
    }
    return ComPtr<IDataObject>(image_fallback);
}

} // namespace smk::windows
