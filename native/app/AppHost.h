#pragma once

#include "core/ClipboardHistory.h"
#include "core/Settings.h"
#include "core/QuickSettingsWheel.h"
#include "platform/windows/ClipboardService.h"
#include "platform/windows/ExtendedActionExecutor.h"
#include "platform/windows/MouseHook.h"
#include "platform/windows/SettingsStore.h"
#include "platform/windows/SingleInstance.h"
#include "platform/windows/TrayIcon.h"
#include "platform/windows/WindowsClipboardHistory.h"
#include "ui/SettingsWindow.h"
#include "ui/WheelWindow.h"
#include "updater/NativeUpdateCoordinator.h"

#include <windows.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace smk::app {

class AppHost final {
public:
    ~AppHost();
    int run(HINSTANCE instance, const std::vector<std::wstring>& arguments);

private:
    bool initialize(HINSTANCE instance, const std::vector<std::wstring>& arguments);
    void shutdown();
    bool create_input_safety_window();
    void destroy_input_safety_window() noexcept;
    static LRESULT CALLBACK input_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_input_message(UINT message, WPARAM wparam, LPARAM lparam);
    bool show_wheel(POINT point);
    void update_wheel(POINT point);
    void finish_wheel(POINT point);
    void cancel_wheel_no_action();
    void toggle_selected_lock();
    void handle_wheel_right_click(POINT point); // 依据右键当时坐标切换轮盘或修改草稿。
    bool commit_quick_settings(); // 正常退出设置轮盘时统一应用和保存。
    bool return_to_clipboard_wheel(); // 使用最新配置与历史原位恢复普通轮盘。
    void toggle_enabled();
    void synchronize_input_pause(); // 将输入线程的急停锁存同步到窗口、托盘与配置。
    void show_settings();
    std::optional<smk::core::AppSettings> save_settings(const smk::core::AppSettings& settings);
    static std::wstring executable_path();
    static bool write_update_health_marker(const std::vector<std::wstring>& arguments);
    static int verify_release_bundle(HINSTANCE instance);
    static void send_ctrl_c(smk::windows::InputGeneration generation);

    HINSTANCE instance_ = nullptr;
    HWND input_window_ = nullptr;
    smk::windows::SingleInstance single_instance_;
    smk::windows::SettingsStore settings_store_;
    smk::core::AppSettings settings_{};
    std::optional<smk::core::QuickSettingsDraft> quick_settings_draft_; // 本次设置轮盘的待提交状态。
    smk::core::ClipboardHistory history_{8};
    smk::ui::WheelWindow wheel_;
    smk::ui::SettingsWindow settings_window_;
    smk::windows::TrayIcon tray_;
    std::unique_ptr<smk::windows::ClipboardService> clipboard_;
    std::unique_ptr<smk::windows::WindowsClipboardHistory> windows_history_;
    std::unique_ptr<smk::windows::MouseHook> mouse_hook_;
    std::unique_ptr<smk::windows::ExtendedActionExecutor> extended_actions_;
    std::unique_ptr<smk::updater::NativeUpdateCoordinator> updater_;
    bool enabled_ = true;
    bool lock_changed_ = false;
    bool shutting_down_ = false;
    bool startup_exit_requested_ = false;
    bool hook_unavailable_notified_ = false;
    smk::windows::InputGeneration wheel_input_generation_ = 0; // 当前轮盘会话的输入代次。
    std::uint32_t wheel_session_generation_ = 0; // 界面当前正在处理的鼠标会话，正常松开后仍消费已排队点击。
    smk::windows::InputGeneration observed_pause_generation_ = 0; // 已完成界面清理的暂停代次。
};

} // namespace smk::app
