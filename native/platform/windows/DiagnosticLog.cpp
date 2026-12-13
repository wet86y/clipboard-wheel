#include "platform/windows/DiagnosticLog.h"
#include "Version.h"

#include "platform/windows/ShortcutIconResolver.h"

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <format>
#include <mutex>
#include <thread>

namespace smk::windows {
#if defined(SMK_DIAGNOSTICS)
namespace {
constexpr std::size_t kMaximumQueuedLines = 4096;
constexpr std::uint64_t kMaximumFileBytes = 2ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaximumFiles = 12;

thread_local DWORD max_queue_delay{}; // 只在主线程累积，随心跳采样清零。
struct ProcessSample { // 心跳线程只收集少量内存数据，写入线程完成系统查询。
    ShortcutIconCacheStats icons;
    DWORD message_max_ms{}; // 取消息时观察到的最长排队时间。
    ULONGLONG heartbeat_max_ms{}; // 窗口心跳间隔最大值。
};

struct Logger {
    bool sample_pending = false; // 最多保留一个未处理资源快照。
    ProcessSample sample{};
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::string> lines;
    std::thread writer;
    std::filesystem::path directory;
    std::wstring current_path;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool stopping = false;
    std::uint64_t bytes = 0;
    unsigned part = 0;
};
Logger logger;

using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
struct DisplayContext {
    std::wstring summary;
    GetDpiForMonitorFn get_dpi = nullptr;
    unsigned index = 0;
};

BOOL CALLBACK append_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM value) {
    auto& context = *reinterpret_cast<DisplayContext*>(value);
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(monitor, &info);
    UINT dpi_x = GetDpiForSystem(), dpi_y = dpi_x;
    if (context.get_dpi) context.get_dpi(monitor, 0, &dpi_x, &dpi_y);
    if (!context.summary.empty()) context.summary += L";";
    context.summary += std::format(L"{}:[{},{},{},{}],dpi={}x{},primary={}", context.index++,
        info.rcMonitor.left, info.rcMonitor.top, info.rcMonitor.right, info.rcMonitor.bottom,
        dpi_x, dpi_y, (info.dwFlags & MONITORINFOF_PRIMARY) != 0);
    return TRUE;
}

std::wstring display_summary() {
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    DisplayContext context;
    if (shcore) context.get_dpi = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
    EnumDisplayMonitors(nullptr, nullptr, append_monitor, reinterpret_cast<LPARAM>(&context));
    if (shcore) FreeLibrary(shcore);
    return context.summary;
}

std::string utf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(std::max(0, count)), '\0');
    if (count > 0) WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), count, nullptr, nullptr);
    return result;
}

std::string escape_json(std::string value) {
    std::string result; result.reserve(value.size() + 16);
    for (const char ch : value) {
        switch (ch) { case '\\': result += "\\\\"; break; case '"': result += "\\\""; break;
        case '\r': result += "\\r"; break; case '\n': result += "\\n"; break; case '\t': result += "\\t"; break;
        default: if (static_cast<unsigned char>(ch) >= 0x20) result += ch; break; }
    }
    return result;
}

void redact(std::string& value, std::string_view key) {
    std::string lower = value; std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::size_t position = 0;
    while ((position = lower.find(key, position)) != std::string::npos) {
        const auto equals = lower.find('=', position + key.size()); if (equals == std::string::npos) break;
        const auto end = value.find(' ', equals + 1); const auto length = (end == std::string::npos ? value.size() : end) - equals - 1;
        value.replace(equals + 1, length, "[redacted]"); lower = value;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        position = equals + 11;
    }
}

std::string sanitize(std::wstring_view details) {
    auto value = utf8(details);
    for (const auto key : {"clipboard_text", "plain_text", "image_content", "path", "url", "window_title", "user_input"}) redact(value, key);
    return escape_json(std::move(value));
}

std::filesystem::path local_log_directory() {
    std::wstring local(32768, L'\0');
    const DWORD count = GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), static_cast<DWORD>(local.size()));
    if (!count || count >= local.size()) return {};
    local.resize(count);
    return std::filesystem::path(local) / L"超级中键" / L"logs";
}

std::wstring timestamp_name() {
    SYSTEMTIME now{}; GetLocalTime(&now);
    return std::format(L"native-diagnostic-{:04}{:02}{:02}-{:02}{:02}{:02}-{}",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, GetCurrentProcessId());
}

bool open_part() {
    if (logger.file != INVALID_HANDLE_VALUE) CloseHandle(logger.file);
    const auto suffix = logger.part == 0 ? L"" : std::format(L"-part{}", logger.part);
    const auto path = logger.directory / (timestamp_name() + suffix + L".log");
    logger.file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    logger.current_path = path.wstring(); logger.bytes = logger.file == INVALID_HANDLE_VALUE ? 0 : GetFileSize(logger.file, nullptr);
    return logger.file != INVALID_HANDLE_VALUE;
}

void rotate_old_files() {
    std::error_code error; std::filesystem::create_directories(logger.directory, error);
    std::vector<std::filesystem::directory_entry> files;
    for (const auto& item : std::filesystem::directory_iterator(logger.directory, error))
        if (item.is_regular_file() && item.path().filename().wstring().starts_with(L"native-diagnostic-")) files.push_back(item);
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) { return left.last_write_time() > right.last_write_time(); });
    for (std::size_t index = kMaximumFiles - 1; index < files.size(); ++index) std::filesystem::remove(files[index].path(), error);
}

DWORD process_threads() noexcept {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 info{sizeof(info)};
    const DWORD pid = GetCurrentProcessId();
    DWORD count = 0;
    if (Thread32First(snapshot, &info)) {
        do {
            if (info.th32OwnerProcessID == pid) ++count;
            info.dwSize = sizeof(info);
        } while (Thread32Next(snapshot, &info));
    }
    CloseHandle(snapshot);
    return count;
}

void record_sample(const ProcessSample& sample) noexcept {
    try {
        // 首次采样无前值，处理器占用率以 -1 标识。后续按逻辑处理器数量折算为整机比例。
        static ULONGLONG previous_tick = 0, previous_cpu = 0;
        const auto now = GetTickCount64();
        const auto process = GetCurrentProcess();
        FILETIME created{}, exited{}, kernel{}, user{};
        double cpu_percent = -1.0;
        if (GetProcessTimes(process, &created, &exited, &kernel, &user)) {
            const auto ticks = [](const FILETIME& value) {
                return (static_cast<ULONGLONG>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
            };
            const auto cpu = ticks(kernel) + ticks(user);
            if (previous_tick && now > previous_tick) {
                const DWORD processors = std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
                cpu_percent = (cpu - previous_cpu) / (100.0 * (now - previous_tick) * processors);
            }
            previous_tick = now;
            previous_cpu = cpu;
        }
        PROCESS_MEMORY_COUNTERS_EX memory{sizeof(memory)};
        (void)GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
        DWORD handles = 0;
        (void)GetProcessHandleCount(process, &handles);
        const auto& icons = sample.icons;
        // 字段依次为处理器占用百分比、工作集和私有提交字节、图形与用户对象、线程、句柄、
        // 最大心跳间隔毫秒、图标缓存数量、像素字节、命中/未命中/淘汰累计次数、排队数。
        diagnostic_event("process.resources", std::format(
            L"cpu_percent={:.3f} working_bytes={} private_bytes={} gdi={} user={} threads={} handles={} "
            L"heartbeat_max_ms={} icons={} icon_bytes={} hits={} misses={} evictions={} pending={} stale={} message_max_ms={}",
            cpu_percent, memory.WorkingSetSize, memory.PrivateUsage, GetGuiResources(process, GR_GDIOBJECTS),
            GetGuiResources(process, GR_USEROBJECTS), process_threads(), handles, sample.heartbeat_max_ms,
            icons.count, icons.pixel_bytes, icons.hits, icons.misses, icons.evictions, icons.pending, icons.stale, sample.message_max_ms));
    } catch (...) {}
}

void writer_loop() {
    for (;;) {
        std::string line;
        {
            std::unique_lock lock(logger.mutex);
            logger.changed.wait(lock, [] { return logger.stopping || logger.sample_pending || !logger.lines.empty(); });
            if (logger.sample_pending) {
                const auto sample = logger.sample;
                logger.sample_pending = false;
                lock.unlock();
                record_sample(sample);
                continue;
            }
            if (logger.lines.empty() && logger.stopping) break;
            line = std::move(logger.lines.front()); logger.lines.pop_front();
        }
        if (logger.bytes + line.size() > kMaximumFileBytes) { ++logger.part; if (!open_part()) continue; }
        DWORD written = 0; if (logger.file != INVALID_HANDLE_VALUE
            && WriteFile(logger.file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr)) {
            logger.bytes += written;
            // Diagnostic phase markers must survive a helper process being terminated after a hang timeout.
            FlushFileBuffers(logger.file);
        }
    }
    if (logger.file != INVALID_HANDLE_VALUE) { FlushFileBuffers(logger.file); CloseHandle(logger.file); logger.file = INVALID_HANDLE_VALUE; }
}
}

void diagnostic_message_delay(unsigned long ms) noexcept {
    if (ms < 0x80000000UL) max_queue_delay = std::max(max_queue_delay, ms);
}

void diagnostic_process_sample(ShortcutIconCacheStats (*stats)() noexcept) noexcept {
    try {
        static thread_local ULONGLONG last_beat = 0, last_report = 0, max_gap = 0;
        const auto now = GetTickCount64();
        if (last_beat) max_gap = std::max(max_gap, now - last_beat);
        last_beat = now;
        if (last_report && now - last_report < 30'000) return;
        last_report = now;
        const ProcessSample sample{stats(), max_queue_delay, max_gap};
        max_queue_delay = 0;
        max_gap = 0;
        {
            const std::scoped_lock lock(logger.mutex);
            if (logger.stopping || !logger.writer.joinable()) return;
            logger.sample = sample;
            logger.sample_pending = true;
        }
        logger.changed.notify_one();
    } catch (...) {}
}

void diagnostic_initialize() noexcept {
    try {
        logger.directory = local_log_directory();
        if (logger.directory.empty()) return;
        rotate_old_files(); if (!open_part()) return;
        logger.stopping = false; logger.writer = std::thread(writer_loop);
        wchar_t module[MAX_PATH]{};
        GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
        const auto process_name = std::filesystem::path(module).filename().wstring();
        diagnostic_event("session.start", std::format(
            L"version={} diagnostics=RelWithDebInfo diagnostic_revision=r2 process={} pid={} system_dpi={} virtual_screen=[{},{},{},{}] displays={}",
            smk::app::kVersionText,
            process_name, GetCurrentProcessId(), GetDpiForSystem(),
            GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
            GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN), display_summary()));
    } catch (...) {}
}

void diagnostic_shutdown() noexcept {
    try {
        diagnostic_event("session.stop");
        { std::scoped_lock lock(logger.mutex); logger.stopping = true; }
        logger.changed.notify_all(); if (logger.writer.joinable()) logger.writer.join();
    } catch (...) {}
}

void diagnostic_event(std::string_view event, std::wstring_view details) noexcept {
    try {
        LARGE_INTEGER counter{}; QueryPerformanceCounter(&counter); SYSTEMTIME now{}; GetLocalTime(&now);
        const auto line = std::format("{{\"time\":\"{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}\",\"qpc\":{},\"pid\":{},\"tid\":{},\"event\":\"{}\",\"details\":\"{}\"}}\r\n",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
            counter.QuadPart, GetCurrentProcessId(), GetCurrentThreadId(), escape_json(std::string(event)), sanitize(details));
        { std::scoped_lock lock(logger.mutex); if (logger.lines.size() >= kMaximumQueuedLines) logger.lines.pop_front(); logger.lines.push_back(line); }
        logger.changed.notify_one();
    } catch (...) {}
}

std::wstring diagnostic_log_path() { std::scoped_lock lock(logger.mutex); return logger.current_path; }
#else
void diagnostic_initialize() noexcept {}
void diagnostic_shutdown() noexcept {}
void diagnostic_event(std::string_view, std::wstring_view) noexcept {}
std::wstring diagnostic_log_path() { return {}; }
#endif
} // namespace smk::windows
