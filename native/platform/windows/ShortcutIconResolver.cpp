#include "platform/windows/ShortcutIconResolver.h"
#include "platform/windows/ExtendedActionExecutor.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace smk::windows {
namespace {

using Microsoft::WRL::ComPtr;

// 唯一所有权保证缓存插入失败、淘汰和服务退出时图标只释放一次。
struct DestroyOwnedIcon {
    void operator()(HICON icon) const noexcept { if (icon) DestroyIcon(icon); }
};
using OwnedIcon = std::unique_ptr<std::remove_pointer_t<HICON>, DestroyOwnedIcon>;

constexpr std::size_t kEntryLimit = 128; // 最近使用的缓存项数上限。
constexpr std::size_t kPixelLimit = 16 * 1024 * 1024; // 像素与蒙版总预算。
constexpr ULONGLONG kFailureMs = 30'000; // 失败路径的重试间隔。
constexpr ULONGLONG kRefreshMs = 2'000; // 正常图标仅在被再次请求时后台复查。

struct Key { // 路径与请求尺寸。界面查询不调用文件系统。
    std::wstring path; // 绑定路径。
    int pixels{}; // 目标像素尺寸。
    bool operator==(const Key&) const = default;
};
struct IconValue { // 单一有效版本，旧版本直接替换。
    Key key;
    OwnedIcon icon;
    ULONGLONG stamp{}; // 文件修改时间。
    ULONGLONG checked{}; // 上次后台复查时刻。
    std::size_t bytes{}; // 实际像素开销。
    bool browser{}; // 是否为支持网址的浏览器。
};
struct Notice { // 只投递代次，不将资源指针放入消息队列。
    HWND window; // 订阅窗口。
    UINT message; // 缓存就绪通知。
    WPARAM generation; // 请求对应的界面代次。
};
struct Request { // 相同路径和尺寸只排队一次。
    Key key;
    std::vector<Notice> listeners;
};
struct State { // 仅工作线程和服务共享，独立于窗口对象的生命周期。
    std::mutex mutex;
    std::list<IconValue> cache; // 表头最近使用，表尾最先淘汰。
    std::list<Request> queue; // 处理中的任务始终位于表头。
    ShortcutIconCacheStats stats;
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr); // 请求到达或退出。
    bool stop{}; // 禁止接收新请求及投递通知。
    bool processing{}; // 保持正在解析的队首任务有效。
    ~State() { if (wake) CloseHandle(wake); }

    IconValue* lookup(const Key& key) {
        const auto it = std::find_if(cache.begin(), cache.end(), [&](const auto& v){ return v.key == key; });
        if (it == cache.end()) return nullptr;
        cache.splice(cache.begin(), cache, it);
        return &cache.front();
    }
    void publish(IconValue value) {
        if (value.bytes > kPixelLimit) {
            value.icon.reset();
            value.bytes = 0;
        }
        if (auto* previous = lookup(value.key)) {
            stats.pixel_bytes -= previous->bytes;
            *previous = std::move(value);
        } else {
            cache.push_front(std::move(value));
        }
        stats.pixel_bytes += cache.front().bytes;
        while (cache.size() > kEntryLimit || stats.pixel_bytes > kPixelLimit) {
            stats.pixel_bytes -= cache.back().bytes;
            ++stats.evictions;
            cache.pop_back();
        }
    }
};

std::wstring expand_environment(const std::wstring& value) {
    if (value.empty()) return {};
    const DWORD required = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
    if (required == 0) return value;
    std::wstring expanded(required, L'\0');
    const DWORD written = ExpandEnvironmentStringsW(value.c_str(), expanded.data(), required);
    if (written == 0 || written > required) return value;
    expanded.resize(written > 0 ? written - 1 : 0);
    return expanded;
}

std::wstring normalized_path(const std::wstring& value, const std::filesystem::path& base = {}) {
    if (value.empty()) return {};
    std::wstring expanded = expand_environment(value);
    if (expanded.size() >= 2 && expanded.front() == L'"' && expanded.back() == L'"')
        expanded = expanded.substr(1, expanded.size() - 2);
    std::filesystem::path path(expanded);
    if (path.is_relative() && !base.empty()) path = base / path;
    std::error_code ignored;
    const auto absolute = std::filesystem::absolute(path, ignored);
    if (!ignored) path = absolute;
    path = path.lexically_normal();
    auto result = path.wstring();
    std::transform(result.begin(), result.end(), result.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return result;
}

unsigned long long write_stamp(const std::wstring& path) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
    ULARGE_INTEGER value{};
    value.LowPart = data.ftLastWriteTime.dwLowDateTime;
    value.HighPart = data.ftLastWriteTime.dwHighDateTime;
    return value.QuadPart;
}

HICON extract_resource_icon(const std::wstring& path, int index, int size) noexcept {
    if (path.empty()) return nullptr;
    HICON large = nullptr;
    HICON small_icon = nullptr;
    const UINT packed_size = MAKELONG(static_cast<WORD>(size), static_cast<WORD>(size));
    if (FAILED(SHDefExtractIconW(path.c_str(), index, 0, &large, &small_icon, packed_size))) return nullptr;
    HICON result = large ? large : small_icon;
    if (large && result != large) DestroyIcon(large);
    if (small_icon && result != small_icon) DestroyIcon(small_icon);
    return result;
}

HICON shell_icon(const std::wstring& path, bool use_file_attributes) noexcept {
    if (path.empty()) return nullptr;
    SHFILEINFOW information{};
    UINT flags = SHGFI_ICON | SHGFI_LARGEICON;
    DWORD attributes = FILE_ATTRIBUTE_NORMAL;
    if (use_file_attributes) {
        flags |= SHGFI_USEFILEATTRIBUTES;
        if (std::filesystem::path(path).extension().empty()) attributes = FILE_ATTRIBUTE_DIRECTORY;
    }
    if (!SHGetFileInfoW(path.c_str(), attributes, &information, sizeof(information), flags)) return nullptr;
    return information.hIcon;
}

std::wstring shortcut_target(IShellLinkW* link) {
    std::vector<wchar_t> target(32768);
    WIN32_FIND_DATAW data{};
    if (SUCCEEDED(link->GetPath(target.data(), static_cast<int>(target.size()), &data, SLGP_RAWPATH))
        && target[0] != L'\0') return expand_environment(target.data());

    PIDLIST_ABSOLUTE item = nullptr;
    if (SUCCEEDED(link->GetIDList(&item)) && item) {
        std::vector<wchar_t> resolved(32768);
        const bool ok = SHGetPathFromIDListW(item, resolved.data()) != FALSE;
        CoTaskMemFree(item);
        if (ok) return resolved.data();
    }
    return {};
}

HICON resolve_uncached(const std::wstring& shortcut_path, int size, bool& browser) noexcept {
    try {
        const auto link_path = normalized_path(shortcut_path);
        const auto link_directory = std::filesystem::path(link_path).parent_path();
        ComPtr<IShellLinkW> link;
        ComPtr<IPersistFile> persist;
        std::wstring target;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(link.GetAddressOf())))
            && SUCCEEDED(link.As(&persist))
            && SUCCEEDED(persist->Load(link_path.c_str(), STGM_READ))) {
            target = normalized_path(shortcut_target(link.Get()), link_directory);
            browser = is_browser(target);
            std::vector<wchar_t> icon_location(32768);
            int icon_index = 0;
            if (SUCCEEDED(link->GetIconLocation(icon_location.data(),
                    static_cast<int>(icon_location.size()), &icon_index))
                && icon_location[0] != L'\0') {
                const auto location = normalized_path(icon_location.data(), link_directory);
                if (auto icon = extract_resource_icon(location, icon_index, size)) return icon;
            }
        }

        if (!target.empty()) {
            if (auto icon = shell_icon(target, false)) return icon;
            if (auto icon = shell_icon(target, true)) return icon;
        }
        if (auto icon = shell_icon(link_path, false)) return icon;
        return shell_icon(link_path, true);
    } catch (...) {
        return nullptr;
    }
}

std::size_t icon_bytes(HICON icon) noexcept {
    if (!icon) return 0;
    ICONINFO info{};
    if (!GetIconInfo(icon, &info)) return kPixelLimit + 1;
    std::size_t bytes = 0;
    for (auto image : {info.hbmColor, info.hbmMask}) {
        if (!image) continue;
        BITMAP bits{};
        if (GetObjectW(image, sizeof(bits), &bits))
            bytes += static_cast<std::size_t>(bits.bmWidthBytes) * bits.bmHeight * bits.bmPlanes;
        else
            bytes = kPixelLimit + 1;
        DeleteObject(image);
    }
    return bytes;
}

// 只在后台或显式同步调用中进行文件系统和系统外壳查询，期间不持锁。
bool resolve(State& state, Key key) {
    const auto path = normalized_path(key.path);
    const auto stamp = write_stamp(path);
    {
        const std::scoped_lock lock(state.mutex);
        if (state.stop) return false;
        if (auto* record = state.lookup(key); record && record->stamp == stamp && record->icon) {
            record->checked = GetTickCount64();
            return false;
        }
    }
    IconValue result{std::move(key)};
    if (stamp) result.icon.reset(resolve_uncached(path, result.key.pixels, result.browser));
    result.stamp = stamp;
    result.checked = GetTickCount64();
    result.bytes = icon_bytes(result.icon.get());
    const std::scoped_lock lock(state.mutex);
    if (state.stop) return false;
    state.publish(std::move(result));
    return true;
}

void run_resolver(std::shared_ptr<State> state) noexcept {
    const HRESULT initialized = OleInitialize(nullptr); // 独立单线程单元，不占用剪贴板线程。
    if (FAILED(initialized)) {
        const std::scoped_lock lock(state->mutex);
        state->stop = true;
        state->queue.clear();
        return;
    }
    for (;;) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        std::unique_lock lock(state->mutex);
        if (state->stop) break;
        if (state->queue.empty()) {
            lock.unlock();
            if (MsgWaitForMultipleObjectsEx(1, &state->wake, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) break;
            continue;
        }
        state->processing = true;
        // 队首处理期间只允许修改订阅者，路径在整个查询期间稳定。
        const auto& key = state->queue.front().key;
        lock.unlock();
        bool changed = false;
        try { changed = resolve(*state, key); } catch (...) { /* 本次缺图保留占位，不循环重试。 */ }
        lock.lock();
        if (state->stop) break;
        if (changed) {
            for (const auto& n : state->queue.front().listeners)
                (void)PostMessageW(n.window, n.message, n.generation, 0);
        }
        state->queue.pop_front();
        state->processing = false;
    }
    OleUninitialize();
}

struct IconService { // 单个按需启动的工作线程。进程退出时同步撤销窗口订阅。
    std::shared_ptr<State> state = std::make_shared<State>();
    std::thread worker;
    bool shutdown(DWORD timeout) noexcept {
        {
            const std::scoped_lock lock(state->mutex);
            state->stop = true;
            for (auto& request : state->queue) request.listeners.clear();
            state->cache.clear();
            state->stats.pixel_bytes = 0;
        }
        if (!worker.joinable()) return true;
        SetEvent(state->wake);
        if (WaitForSingleObject(worker.native_handle(), timeout) == WAIT_OBJECT_0) {
            worker.join();
            return true;
        }
        // 网络外壳可能永不返回，工作线程只持独立状态，不能再回调窗口。
        worker.detach();
        return false;
    }
    ~IconService() { (void)shutdown(0); }
};

IconService& service() {
    static IconService icons;
    return icons;
}

} // namespace

HICON resolve_shortcut_icon(const std::wstring& shortcut_path, int desired_size_pixels) noexcept {
    if (shortcut_path.empty()) return nullptr;
    try {
        auto& state = *service().state;
        const Key key{shortcut_path, std::clamp(desired_size_pixels, 16, 256)};
        (void)resolve(state, key);
        const std::scoped_lock lock(state.mutex);
        const auto* hit = state.lookup(key);
        return hit && hit->icon ? CopyIcon(hit->icon.get()) : nullptr;
    } catch (...) { return nullptr; }
}

HICON request_shortcut_icon(const std::wstring& path, int pixels, HWND window,
    UINT message, WPARAM generation, bool* browser) noexcept {
    if (browser) *browser = false;
    if (path.empty() || !window) return nullptr;
    try {
        auto& icons = service();
        auto& state = *icons.state;
        const Key key{path, std::clamp(pixels, 16, 256)};
        const std::scoped_lock lock(state.mutex);
        if (state.stop || !state.wake) return nullptr;
        auto* hit = state.lookup(key);
        if (hit) {
            ++state.stats.hits;
            if (browser) *browser = hit->browser;
        } else ++state.stats.misses;
        if (!hit || GetTickCount64() - hit->checked >= (hit->icon ? kRefreshMs : kFailureMs)) {
            if (!icons.worker.joinable()) icons.worker = std::thread(run_resolver, icons.state);
            auto pending = std::find_if(state.queue.begin(), state.queue.end(),
                [&](const auto& item){ return item.key == key; });
            if (pending == state.queue.end()) {
                if (state.queue.size() >= kEntryLimit) {
#if defined(SMK_DIAGNOSTICS)
                    state.stats.stale += state.queue.back().listeners.size();
#endif
                    state.queue.pop_back();
                }
                pending = state.queue.insert(state.queue.end(), Request{key, {}});
            }
            auto& listeners = pending->listeners;
            const auto existing = std::find_if(listeners.begin(), listeners.end(),
                [&](const auto& notice){ return notice.window == window && notice.message == message; });
            if (existing != listeners.end()) {
#if defined(SMK_DIAGNOSTICS)
                if (existing->generation != generation) ++state.stats.stale;
#endif
                existing->generation = generation;
            }
            else listeners.push_back({window, message, generation});
            SetEvent(state.wake);
        }
        return hit && hit->icon ? CopyIcon(hit->icon.get()) : nullptr;
    } catch (...) { return nullptr; }
}

void cancel_shortcut_icon_requests(HWND window) noexcept {
    try {
        auto& state = *service().state;
        const std::scoped_lock lock(state.mutex);
        for (auto it = state.queue.begin(); it != state.queue.end();) {
            [[maybe_unused]] const auto removed = std::erase_if(it->listeners,
                [window](const auto& n){ return n.window == window; });
#if defined(SMK_DIAGNOSTICS)
            state.stats.stale += removed;
#endif
            if (it->listeners.empty() && !(state.processing && it == state.queue.begin())) it = state.queue.erase(it);
            else ++it;
        }
    } catch (...) {}
}

void clear_shortcut_icon_cache() noexcept {
    try {
        auto& state = *service().state;
        const std::scoped_lock lock(state.mutex);
        state.cache.clear();
        state.stats.pixel_bytes = 0;
    } catch (...) {}
}

bool shutdown_shortcut_icons(DWORD timeout_ms) noexcept {
    try { return service().shutdown(timeout_ms); } catch (...) { return false; }
}

ShortcutIconCacheStats shortcut_icon_cache_stats() noexcept {
    try {
        auto& state = *service().state;
        const std::scoped_lock lock(state.mutex);
        auto stats = state.stats;
        stats.count = state.cache.size();
        stats.pending = state.queue.size();
        return stats;
    } catch (...) { return {}; }
}

} // namespace smk::windows
