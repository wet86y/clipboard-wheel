#pragma once

#include <windows.h>
#include <cstddef>
#include <string>

namespace smk::windows {

// 同步查询只用于非界面调用方和测试。返回的独立图标由调用方通过 DestroyIcon（销毁图标）释放。
[[nodiscard]] HICON resolve_shortcut_icon(
    const std::wstring& shortcut_path,
    int desired_size_pixels = 32) noexcept;

// 界面线程只查询内存。未命中时返回空并合并后台任务，完成后以 generation（窗口代次）通知重查。
// 返回的是独立图标，browser（浏览器标记）按实际快捷方式目标判断，不按显示名称猜测。
[[nodiscard]] HICON request_shortcut_icon(const std::wstring& path, int pixels,
    HWND window, UINT message, WPARAM generation, bool* browser = nullptr) noexcept;
void cancel_shortcut_icon_requests(HWND window) noexcept; // 隐藏或销毁窗口时撤销通知。
void clear_shortcut_icon_cache() noexcept; // 内存压力时回收可重新创建的图标。
bool shutdown_shortcut_icons(DWORD timeout_ms) noexcept; // 在宿主剩余退出预算内等待，超时隔离工作线程。

struct ShortcutIconCacheStats { // 图标缓存计数，不记录用户路径。
    std::size_t count{}; // 缓存项数，包含暂时失败的路径。
    std::size_t pixel_bytes{}; // 图标位图及蒙版字节数。
    std::size_t hits{}, misses{}, evictions{}; // 命中、未命中、淘汰次数。
    std::size_t stale{}; // 已取消、被新代次替代或因队列满而放弃的订阅总数。
    std::size_t pending{}; // 已合并的待处理请求数。
};
[[nodiscard]] ShortcutIconCacheStats shortcut_icon_cache_stats() noexcept;

} // namespace smk::windows
