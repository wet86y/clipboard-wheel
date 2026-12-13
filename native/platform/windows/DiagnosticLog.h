#pragma once

#include <string>
#include <string_view>

namespace smk::windows {

#if defined(SMK_DIAGNOSTICS)
void diagnostic_message_delay(unsigned long ms) noexcept; // 主线程从消息入队至取出的毫秒数。
struct ShortcutIconCacheStats; // 由宿主按需提供的匿名图标缓存汇总。
void diagnostic_process_sample(ShortcutIconCacheStats (*stats)() noexcept) noexcept; // 仅记录计数，耗时查询交给日志线程。
void diagnostic_initialize() noexcept;
void diagnostic_shutdown() noexcept;
void diagnostic_event(std::string_view event, std::wstring_view details = {}) noexcept;
[[nodiscard]] std::wstring diagnostic_log_path();
#else
inline void diagnostic_initialize() noexcept {}
inline void diagnostic_shutdown() noexcept {}
inline void diagnostic_event(std::string_view, std::wstring_view = {}) noexcept {}
[[nodiscard]] inline std::wstring diagnostic_log_path() { return {}; }
#endif

} // namespace smk::windows

#if defined(SMK_DIAGNOSTICS)
#define SMK_DIAGNOSTIC_PROCESS_SAMPLE() ::smk::windows::diagnostic_process_sample(&::smk::windows::shortcut_icon_cache_stats)
#define SMK_DIAGNOSTIC_EVENT(event_name, event_details) ::smk::windows::diagnostic_event((event_name), (event_details))
#else
#define SMK_DIAGNOSTIC_PROCESS_SAMPLE() ((void)0)
#define SMK_DIAGNOSTIC_EVENT(event_name, event_details) ((void)0)
#endif
