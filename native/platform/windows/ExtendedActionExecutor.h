#pragma once

#include "core/Settings.h"
#include "platform/windows/HotkeyCodec.h"
#include "platform/windows/KeyboardInput.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace smk::windows {

// 按解析后的目标程序判断浏览器，设置与实际启动共用此规则。
[[nodiscard]] bool is_browser(const std::wstring& path);

struct ShortcutLaunchInfo {
    std::wstring target_path; // 快捷方式指向的目标路径。
    std::wstring arguments; // 原快捷方式中的启动参数。
    std::wstring working_directory; // 原快捷方式中的工作目录。
    bool run_as_administrator = false; // 快捷方式要求以管理员身份运行。
};

struct ExtendedProcessLaunchRequest { // 应用进程启动请求；可注入启动器进行权限场景回归。
    std::wstring executable; // 应用程序路径。
    std::wstring arguments; // 已按应用兼容规则组装的启动参数。
    std::wstring working_directory; // 启动时使用的工作目录。
    bool run_as_administrator = false; // 通过系统 runas（以管理员身份运行）请求授权。
};

struct ExtendedProcessLaunchResult { // 启动结果；成功返回的进程句柄由执行器负责关闭。
    HANDLE handle = nullptr; // 可选的目标进程句柄。
    DWORD pid = 0; // 目标进程标识。
    bool succeeded = false; // 启动请求是否成功。
    DWORD error = ERROR_SUCCESS; // 启动失败时立即保存的 Windows 错误码。
};

using ExtendedProcessLauncher = std::function<ExtendedProcessLaunchResult(const ExtendedProcessLaunchRequest&)>; // 应用进程启动器。

[[nodiscard]] std::optional<std::wstring> normalize_browser_launch_url(std::wstring_view value);
[[nodiscard]] std::optional<ShortcutLaunchInfo> resolve_shortcut(const std::wstring& shortcut_path);
[[nodiscard]] std::wstring build_browser_launch_arguments(
    const ShortcutLaunchInfo& shortcut,
    std::wstring_view configured_url,
    bool& url_applied);
using ExtendedKeyEventSender = std::function<bool(WORD key, bool key_up)>;
[[nodiscard]] bool dispatch_extended_hotkey(
    const std::vector<WORD>& keys,
    const ExtendedKeyEventSender& sender);
[[nodiscard]] bool send_extended_hotkey(const std::vector<WORD>& keys);
[[nodiscard]] int run_shell_open_helper(const std::wstring& target);
#if defined(SMK_DIAGNOSTICS)
[[nodiscard]] int run_shell_hang_helper_test();
[[nodiscard]] int run_shell_timeout_self_test();
#endif

class ExtendedActionExecutor final {
public:
    explicit ExtendedActionExecutor(ExtendedProcessLauncher process_launcher = {});
    ~ExtendedActionExecutor();
    ExtendedActionExecutor(const ExtendedActionExecutor&) = delete;
    ExtendedActionExecutor& operator=(const ExtendedActionExecutor&) = delete;

    bool start();
    void enqueue(smk::core::ExtendedWheelActionSlot action,
        InputGeneration generation = keyboard_input().generation());
    void cancel_pending(); // 取消尚未出队的动作；已经出队的动作仍须核对输入代次。
    bool shutdown(DWORD timeout_ms = 5000) noexcept;

private:
    struct Implementation;
    void worker_main();

    ExtendedProcessLauncher process_launcher_; // 默认使用系统接口；测试可替换为无授权弹窗的启动器。
    std::mutex mutex_;
    std::condition_variable wake_;
    struct QueuedAction {
        smk::core::ExtendedWheelActionSlot action;
        InputGeneration generation = 0; // 动作发起时的输入代次。
    };
    std::deque<QueuedAction> queue_;
    std::thread worker_;
    HANDLE stopped_event_ = nullptr;
    std::unique_ptr<Implementation> implementation_;
    std::atomic_bool stop_requested_ = false;
    bool stopping_ = false;
};

} // namespace smk::windows
