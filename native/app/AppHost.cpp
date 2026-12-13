#include "app/AppHost.h"
#include "platform/windows/ShortcutIconResolver.h"
#include "Version.h"

#include "platform/windows/AutoStart.h"
#include "platform/windows/CrashHandler.h"
#include "platform/windows/DiagnosticLog.h"
#include "platform/windows/ElevationService.h"
#include "platform/windows/ManagedShortcutStore.h"
#include "platform/windows/StartupTrace.h"
#include "platform/windows/ShortcutDropHelper.h"
#include "updater/UpdatePolicy.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <wtsapi32.h>

namespace smk::app {
namespace {

bool has_argument(const std::vector<std::wstring>& arguments, const wchar_t* expected) {
    return std::any_of(arguments.begin(), arguments.end(), [&](const std::wstring& value) {
        return _wcsicmp(value.c_str(), expected) == 0;
    });
}

std::optional<std::wstring> argument_value(const std::vector<std::wstring>& arguments, const wchar_t* expected) {
    for (std::size_t index = 0; index + 1 < arguments.size(); ++index)
        if (_wcsicmp(arguments[index].c_str(), expected) == 0) return arguments[index + 1];
    return {};
}

std::string utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(std::max(0, count)), '\0');
    if (count) WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), count, nullptr, nullptr);
    return result;
}

} // namespace

constexpr wchar_t kInputSafetyClass[] = L"SuperMiddleKeyNativeInputSafety";
constexpr UINT_PTR kInputHeartbeatTimer = 1;
constexpr UINT kInputHeartbeatMs = 250;

AppHost::~AppHost() { shutdown(); }

int AppHost::run(HINSTANCE instance, const std::vector<std::wstring>& arguments) {
    SMK_DIAGNOSTIC_EVENT("process.arguments", std::format(
        L"count={} admin_restart={} shortcut_helper={} shell_helper={} verify_release={}", arguments.size(),
        has_argument(arguments, L"--admin-restart"), has_argument(arguments, L"--shortcut-drop-helper"),
        has_argument(arguments, L"--shell-open-helper"),
        has_argument(arguments, L"--verify-release")));
    if (const auto target = argument_value(arguments, L"--shell-open-helper"))
        return smk::windows::run_shell_open_helper(*target);
#if defined(SMK_DIAGNOSTICS)
    if (has_argument(arguments, L"--diagnostic-shell-hang-helper"))
        return smk::windows::run_shell_hang_helper_test();
    if (has_argument(arguments, L"--diagnostic-shell-timeout-test"))
        return smk::windows::run_shell_timeout_self_test();
#endif
    for (std::size_t index = 0; index + 1 < arguments.size(); ++index) {
        if (_wcsicmp(arguments[index].c_str(), L"--shortcut-drop-helper") == 0)
            return smk::windows::run_shortcut_drop_helper(instance, arguments[index + 1]);
    }
    if (has_argument(arguments, L"--verify-release")) return verify_release_bundle(instance);
    if (!initialize(instance, arguments)) return startup_exit_requested_ ? 0 : 1;
    (void)write_update_health_marker(arguments);
    MSG message{};
    BOOL get_message = FALSE;
    while ((get_message = GetMessageW(&message, nullptr, 0, 0)) > 0) {
#if defined(SMK_DIAGNOSTICS)
        // 只统计实际排队的消息。绘制和计时消息可能由系统按需生成。
        if (message.time && message.message != WM_PAINT && message.message != WM_TIMER)
            smk::windows::diagnostic_message_delay(GetTickCount() - message.time);
#endif
        synchronize_input_pause();
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (get_message == -1)
        SMK_STARTUP_TRACE(L"main GetMessage failed error=" + std::to_wstring(GetLastError()));
    shutdown();
    return get_message == -1 ? 2 : static_cast<int>(message.wParam);
}

bool AppHost::initialize(HINSTANCE instance, const std::vector<std::wstring>& arguments) {
    smk::windows::crash_set_phase(L"app_initialize");
    SMK_STARTUP_TRACE(L"initialize begin");
    instance_ = instance;
    const bool takeover = has_argument(arguments, L"--admin-restart");
    if (!single_instance_.acquire(L"Local\\SuperMiddleKey.SingleInstance", takeover)) {
        SMK_STARTUP_TRACE(L"single instance rejected");
        return false;
    }
    SMK_STARTUP_TRACE(L"single instance acquired");

    std::wstring executable_name_error;
    const auto executable = std::filesystem::path(executable_path());
    const auto normalization = smk::updater::normalize_executable_name(
        instance, executable, L"超级中键.exe", executable_name_error);
    if (normalization == smk::updater::ExecutableNameNormalizationResult::relaunch_started) {
        SMK_STARTUP_TRACE(L"canonical executable name relaunch started");
        startup_exit_requested_ = true;
        return false;
    }
    if (normalization == smk::updater::ExecutableNameNormalizationResult::failed) {
        SMK_STARTUP_TRACE(L"canonical executable name normalization skipped: " + executable_name_error);
    }

    settings_ = settings_store_.load();
    smk::windows::ManagedShortcutStore{}.cleanup_unreferenced(settings_);
    SMK_STARTUP_TRACE(L"settings loaded");
    SMK_DIAGNOSTIC_EVENT("elevation.state", std::format(
        L"process_elevated={} setting_enabled={} admin_restart={}",
        smk::windows::is_administrator(), settings_.run_as_administrator_enabled, takeover));
    enabled_ = settings_.mouse.middle_button_capture_enabled;
    if (enabled_) smk::windows::keyboard_input().resume();
    else smk::windows::keyboard_input().pause();
    if (!wheel_.create(instance)) {
        SMK_STARTUP_TRACE(L"wheel create failed HRESULT=" + std::to_wstring(static_cast<unsigned long>(wheel_.creation_error())));
        return false;
    }
    SMK_STARTUP_TRACE(L"wheel created");
    wheel_.set_failure_callback([this] {
        if (mouse_hook_) mouse_hook_->cancel_session(wheel_session_generation_);
        cancel_wheel_no_action();
    });
    std::string update_repository = "wet86y/clipboard-wheel";
#if defined(SMK_DIAGNOSTICS)
    if (const auto test_repository = argument_value(arguments, L"--update-test-repository"))
        update_repository = utf8(*test_repository);
#endif
    desktop_update_kit::ClientOptions update_options{
        update_repository == "wet86y/clipboard-wheel"
            ? L"clipboard-wheel"
            : L"clipboard-wheel-update-integration",
        std::move(update_repository),
        "super-middle-key.exe",
        "super-middle-key.exe.sha256",
        desktop_update_kit::Version{kVersionMajor, kVersionMinor, kVersionPatch}};
    updater_ = std::make_unique<smk::updater::NativeUpdateCoordinator>(instance, executable_path(),
        std::move(update_options),
        settings_.update.use_acceleration_nodes,
        smk::updater::production_update_ui_enabled,
        [] { PostQuitMessage(0); });
    if (!settings_window_.create(instance,
            [this](const smk::core::AppSettings& settings) { return save_settings(settings); },
            updater_.get(), std::wstring(kVersionText))) {
        SMK_STARTUP_TRACE(L"settings window create failed");
        return false;
    }
    SMK_STARTUP_TRACE(L"settings window created");
    if (!create_input_safety_window()) {
        SMK_STARTUP_TRACE(L"input safety window create failed");
        return false;
    }

    // 原始历史完整保留，超过软预算只清理可重建缓存。
    const auto reclaim = [this] {
        if (!history_.over_soft_budget()) return;
        wheel_.release_unused_cache();
        smk::windows::clear_shortcut_icon_cache();
    };
    clipboard_ = std::make_unique<smk::windows::ClipboardService>(history_, reclaim, settings_.clipboard.capture_images);
    clipboard_->set_clean_spreadsheet_plain_text(settings_.clipboard.clean_spreadsheet_plain_text,
        settings_.clipboard.clean_spreadsheet_line_breaks);
    if (!clipboard_->start(instance)) {
        SMK_STARTUP_TRACE(L"clipboard listener start failed");
        return false;
    }
    SMK_STARTUP_TRACE(L"clipboard listener started");
    clipboard_->capture_current();
    SMK_STARTUP_TRACE(L"initial clipboard captured");
    windows_history_ = std::make_unique<smk::windows::WindowsClipboardHistory>(history_, reclaim);
    (void)windows_history_->start(instance, static_cast<std::size_t>(settings_.clipboard.max_history_items),
        settings_.clipboard.capture_images);
    SMK_STARTUP_TRACE(L"WinRT history scheduled");
    extended_actions_ = std::make_unique<smk::windows::ExtendedActionExecutor>();
    if (!extended_actions_->start()) {
        SMK_STARTUP_TRACE(L"extended action executor start failed");
        return false;
    }

    mouse_hook_ = std::make_unique<smk::windows::MouseHook>(input_window_);
    mouse_hook_->set_enabled(enabled_);
    if (!mouse_hook_->start()) {
        SMK_STARTUP_TRACE(L"mouse hook thread start failed; capture unavailable");
        mouse_hook_.reset();
    } else {
        mouse_hook_->heartbeat();
        SMK_STARTUP_TRACE(L"mouse hook thread started");
    }

    smk::windows::TrayIcon::Callbacks tray_callbacks;
    tray_callbacks.toggle = [this] { toggle_enabled(); };
    tray_callbacks.settings = [this] { show_settings(); };
    tray_callbacks.clear_history = [this] { history_.clear(); wheel_.release_unused_cache(); };
    tray_callbacks.exit = [] { PostQuitMessage(0); };
    if (!tray_.create(instance, std::move(tray_callbacks))) {
        SMK_STARTUP_TRACE(L"tray create failed");
        return false;
    }
    tray_.set_enabled(enabled_);
    SMK_STARTUP_TRACE(L"initialize complete");
    smk::windows::crash_set_phase(L"app_running");
    return true;
}

void AppHost::shutdown() {
    if (shutting_down_) return;
    shutting_down_ = true;
    smk::windows::crash_set_phase(L"app_shutdown");
    SMK_STARTUP_TRACE(L"shutdown begin");
    smk::windows::keyboard_input().pause();
    smk::windows::keyboard_input().retry_releases();
    const ULONGLONG shutdown_deadline = GetTickCount64() + 5000;
    const auto remaining_shutdown_ms = [&]() -> DWORD {
        const ULONGLONG now = GetTickCount64();
        return now >= shutdown_deadline ? 0 : static_cast<DWORD>(shutdown_deadline - now);
    };
    SMK_DIAGNOSTIC_EVENT("shutdown.stage", L"stage=cancel_input phase=begin");
    cancel_wheel_no_action();
    if (mouse_hook_) {
        mouse_hook_->set_enabled(false);
        if (mouse_hook_->stop(remaining_shutdown_ms())) mouse_hook_.reset();
        else {
            SMK_STARTUP_TRACE(L"mouse hook stop timed out; retaining isolated worker state until process exit");
            (void)mouse_hook_.release();
        }
    }
    destroy_input_safety_window();
    SMK_DIAGNOSTIC_EVENT("shutdown.stage", L"stage=cancel_input phase=end");
    single_instance_.release();
    SMK_DIAGNOSTIC_EVENT("shutdown.stage", L"stage=single_instance_released phase=end");
    if (extended_actions_) {
        SMK_DIAGNOSTIC_EVENT("shutdown.stage", L"stage=extended_actions phase=begin");
        const bool stopped = extended_actions_->shutdown(remaining_shutdown_ms());
        SMK_DIAGNOSTIC_EVENT("shutdown.stage", std::format(
            L"stage=extended_actions phase=end success={}", stopped));
        if (stopped) extended_actions_.reset();
        else (void)extended_actions_.release();
    }
    settings_window_.detach_update_controller();
    if (updater_) {
        SMK_DIAGNOSTIC_EVENT("shutdown.stage", L"stage=updater phase=begin");
        const bool stopped = updater_->shutdown(remaining_shutdown_ms());
        SMK_DIAGNOSTIC_EVENT("shutdown.stage", std::format(
            L"stage=updater phase=end success={}", stopped));
        if (stopped) updater_.reset();
        else {
            SMK_STARTUP_TRACE(L"update worker stop timed out; retaining isolated worker state until process exit");
            (void)updater_.release();
        }
    }
    if (windows_history_) {
        SMK_DIAGNOSTIC_EVENT("shutdown.stage", L"stage=windows_history phase=begin");
        const bool stopped = windows_history_->stop(remaining_shutdown_ms());
        SMK_DIAGNOSTIC_EVENT("shutdown.stage", std::format(
            L"stage=windows_history phase=end success={}", stopped));
        if (stopped) windows_history_.reset();
        else (void)windows_history_.release();
    }
    if (clipboard_) clipboard_->stop(remaining_shutdown_ms());
    clipboard_.reset();
    (void)smk::windows::shutdown_shortcut_icons(remaining_shutdown_ms());
    tray_.destroy();
    SMK_STARTUP_TRACE(L"shutdown complete");
}

bool AppHost::create_input_safety_window() {
    WNDCLASSEXW window_class{sizeof(window_class)};
    window_class.hInstance = instance_;
    window_class.lpfnWndProc = input_window_proc;
    window_class.lpszClassName = kInputSafetyClass;
    RegisterClassExW(&window_class);
    input_window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kInputSafetyClass, L"", WS_POPUP, 0, 0, 0, 0,
        nullptr, nullptr, instance_, this);
    if (!input_window_) return false;
    (void)WTSRegisterSessionNotification(input_window_, NOTIFY_FOR_THIS_SESSION);
    return SetTimer(input_window_, kInputHeartbeatTimer, kInputHeartbeatMs, nullptr) != 0;
}

void AppHost::destroy_input_safety_window() noexcept {
    if (!input_window_) return;
    KillTimer(input_window_, kInputHeartbeatTimer);
    WTSUnRegisterSessionNotification(input_window_);
    DestroyWindow(input_window_);
    input_window_ = nullptr;
}

LRESULT CALLBACK AppHost::input_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<AppHost*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        self = static_cast<AppHost*>(create->lpCreateParams);
        self->input_window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    return self ? self->handle_input_message(message, wparam, lparam)
        : DefWindowProcW(window, message, wparam, lparam);
}

LRESULT AppHost::handle_input_message(UINT message, WPARAM wparam, LPARAM lparam) {
    synchronize_input_pause();
    if (mouse_hook_ && wheel_.visible() && !mouse_hook_->accepts_session(wheel_session_generation_))
        cancel_wheel_no_action();
    if (message == smk::windows::MouseHook::kEventMessage && mouse_hook_) {
        const auto event = static_cast<smk::windows::MouseHookEvent>(wparam);
        const auto generation = static_cast<std::uint32_t>(lparam);
        if (event == smk::windows::MouseHookEvent::emergency_pause) return 0;
        if (event == smk::windows::MouseHookEvent::availability_changed) {
            const bool available = mouse_hook_->available();
            tray_.set_capture_available(available, !available && !hook_unavailable_notified_);
            hook_unavailable_notified_ = hook_unavailable_notified_ || !available;
            if (available) hook_unavailable_notified_ = false;
            return 0;
        }
        const auto event_point = mouse_hook_->take_event_point(event, generation);
        if (!mouse_hook_->accepts_session(generation)) {
            if (event == smk::windows::MouseHookEvent::mouse_move)
                mouse_hook_->complete_move(generation);
            return 0;
        }
        if (!event_point) return 0;
        const POINT point = *event_point;
        if (event != smk::windows::MouseHookEvent::middle_down
            && event != smk::windows::MouseHookEvent::cancel
            && generation != wheel_session_generation_) {
            if (event == smk::windows::MouseHookEvent::mouse_move) mouse_hook_->complete_move(generation);
            return 0;
        }
        switch (event) {
        case smk::windows::MouseHookEvent::middle_down: {
            wheel_session_generation_ = generation;
            const bool shown = show_wheel(point);
            mouse_hook_->acknowledge_show(generation, shown);
            if (!shown) cancel_wheel_no_action();
            break;
        }
        case smk::windows::MouseHookEvent::mouse_move:
            if (wheel_.visible()) update_wheel(point);
            mouse_hook_->complete_move(generation);
            break;
        case smk::windows::MouseHookEvent::middle_up:
            finish_wheel(point);
            break;
        case smk::windows::MouseHookEvent::right_down:
            if (wheel_.visible()) handle_wheel_right_click(point);
            break;
        case smk::windows::MouseHookEvent::cancel:
            cancel_wheel_no_action();
            break;
        default: break;
        }
        return 0;
    }
    if (message == WM_TIMER && wparam == kInputHeartbeatTimer) {
        if (mouse_hook_) mouse_hook_->heartbeat();
        SMK_DIAGNOSTIC_PROCESS_SAMPLE();
        return 0;
    }
    if (message == WM_WTSSESSION_CHANGE) {
        switch (wparam) {
        case WTS_SESSION_LOCK:
        case WTS_SESSION_LOGOFF:
            cancel_wheel_no_action();
            if (mouse_hook_) mouse_hook_->suspend();
            if (clipboard_) clipboard_->suspend_capture();
            break;
        case WTS_CONSOLE_DISCONNECT:
        case WTS_REMOTE_DISCONNECT:
            cancel_wheel_no_action();
            if (mouse_hook_) mouse_hook_->suspend();
            if (clipboard_) clipboard_->suspend_capture(smk::windows::ClipboardCapturePauseReason::disconnected);
            break;
        case WTS_SESSION_UNLOCK:
        case WTS_SESSION_LOGON:
            if (mouse_hook_) mouse_hook_->resume();
            if (clipboard_) clipboard_->resume_capture();
            break;
        case WTS_CONSOLE_CONNECT:
        case WTS_REMOTE_CONNECT:
            if (mouse_hook_) mouse_hook_->resume();
            if (clipboard_) clipboard_->resume_capture(smk::windows::ClipboardCapturePauseReason::disconnected);
            break;
        default: break;
        }
        return 0;
    }
    if (message == WM_POWERBROADCAST) {
        if (wparam == PBT_APMSUSPEND) {
            cancel_wheel_no_action();
            if (mouse_hook_) mouse_hook_->suspend();
            if (clipboard_) clipboard_->suspend_capture(smk::windows::ClipboardCapturePauseReason::power);
        } else if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND) {
            if (mouse_hook_) mouse_hook_->resume();
            if (clipboard_) clipboard_->resume_capture(smk::windows::ClipboardCapturePauseReason::power);
        }
        return TRUE;
    }
    if (message == WM_DISPLAYCHANGE) {
        cancel_wheel_no_action();
        if (mouse_hook_) { mouse_hook_->suspend(); mouse_hook_->resume(); }
        return 0;
    }
    if (message == WM_QUERYENDSESSION) {
        cancel_wheel_no_action();
        if (mouse_hook_) mouse_hook_->suspend();
        return TRUE;
    }
    if (message == WM_ENDSESSION && wparam) {
        cancel_wheel_no_action();
        if (mouse_hook_) mouse_hook_->suspend();
        return 0;
    }
    return DefWindowProcW(input_window_, message, wparam, lparam);
}

bool AppHost::show_wheel(POINT point) {
    const auto input_generation = smk::windows::keyboard_input().generation();
    if (!enabled_ || !smk::windows::keyboard_input().accepts(input_generation)) return false;
    wheel_input_generation_ = input_generation;
    quick_settings_draft_.reset();
    lock_changed_ = false;
    const auto capacity = static_cast<std::size_t>(settings_.wheel.sector_count - (settings_.wheel.quick_copy ? 1 : 0));
    const auto entries = history_.snapshot_for_wheel(capacity);
    return wheel_.show(point, smk::core::build_wheel_slots(entries, settings_.wheel.sector_count,
        settings_.wheel.quick_copy), settings_, settings_window_.wheel_preview());
}

void AppHost::update_wheel(POINT point) { wheel_.update_pointer(point); }

void AppHost::finish_wheel(POINT point) {
    if (!wheel_.visible()) return;
    const auto input_generation = wheel_input_generation_;
    if (!smk::windows::keyboard_input().accepts(input_generation)) { cancel_wheel_no_action(); return; }
    if (wheel_.is_quick_settings()) {
        wheel_.hide();
        (void)commit_quick_settings();
        return;
    }
    wheel_.update_pointer(point);
    const auto selection = wheel_.selection();
    wheel_.hide();
    if (lock_changed_ || !smk::windows::keyboard_input().accepts(input_generation)
        || (mouse_hook_ && !mouse_hook_->accepts_session(wheel_session_generation_))) return;
    if (const auto* action = std::get_if<smk::core::ExtendedWheelActionSlot>(&selection)) {
        SMK_DIAGNOSTIC_EVENT("extended.selected", std::format(
            L"slot={} mode={} configured={}", action->slot_index, action->mode, action->configured()));
        if (extended_actions_) extended_actions_->enqueue(*action, input_generation);
        return;
    }
    const auto* entry = std::get_if<smk::core::ClipboardEntry>(&selection);
    if (!entry) return;
    if (entry->is_quick_copy) send_ctrl_c(input_generation);
    else (void)clipboard_->paste_entry(*entry, smk::core::PasteMode::smart, input_generation);
}

void AppHost::cancel_wheel_no_action() {
    quick_settings_draft_.reset();
    lock_changed_ = false;
    wheel_.hide_immediately();
}

void AppHost::handle_wheel_right_click(POINT point) {
    if (!smk::windows::keyboard_input().accepts(wheel_input_generation_)) {
        cancel_wheel_no_action();
        return;
    }
    wheel_.update_pointer(point);
    if (wheel_.is_center_point(point)) {
        if (wheel_.is_quick_settings()) {
            if (!commit_quick_settings()) return;
            (void)return_to_clipboard_wheel();
        } else {
            quick_settings_draft_.emplace(settings_);
            if (!wheel_.show_quick_settings(*quick_settings_draft_)) cancel_wheel_no_action();
        }
        return;
    }
    if (wheel_.is_quick_settings()) {
        if (const auto setting = wheel_.precise_quick_setting_at(point); setting && quick_settings_draft_) {
            quick_settings_draft_->toggle(*setting);
            if (!wheel_.refresh_quick_settings(*quick_settings_draft_)) cancel_wheel_no_action();
        }
        return;
    }
    toggle_selected_lock();
}

bool AppHost::commit_quick_settings() {
    if (!quick_settings_draft_) return true;
    const auto may_commit = [this] {
        return smk::windows::keyboard_input().accepts(wheel_input_generation_)
            && (!mouse_hook_ || mouse_hook_->accepts_session(wheel_session_generation_));
    };
    if (!may_commit()) {
        cancel_wheel_no_action();
        return false;
    }
    const auto draft = *quick_settings_draft_;
    const bool changed = draft.has_setting_changes(settings_);
    const auto previous = settings_;
    auto accepted = previous;
    draft.apply_changes_to(accepted);
    smk::core::normalize_settings(accepted);
    std::wstring error;
    if (changed && !settings_store_.save(accepted, error, may_commit)) {
        // 写入失败时不应用任何开关，也不执行待清空动作；先结束捕获再显示错误。
        const bool cancelled = !may_commit();
        if (mouse_hook_) mouse_hook_->cancel_session(wheel_session_generation_);
        cancel_wheel_no_action();
        if (!cancelled) MessageBoxW(nullptr, error.c_str(), L"快捷设置保存失败", MB_OK | MB_ICONERROR);
        return false;
    }
    if (!may_commit()) {
        std::wstring rollback_error;
        if (changed) {
            (void)settings_store_.save(previous, rollback_error);
        }
        cancel_wheel_no_action();
        if (!rollback_error.empty()) MessageBoxW(nullptr, rollback_error.c_str(), L"取消快捷设置时恢复失败", MB_OK | MB_ICONERROR);
        return false;
    }
    if (changed) {
        settings_ = std::move(accepted);
        clipboard_->set_capture_images(settings_.clipboard.capture_images);
        clipboard_->set_clean_spreadsheet_plain_text(settings_.clipboard.clean_spreadsheet_plain_text,
            settings_.clipboard.clean_spreadsheet_line_breaks);
        settings_window_.synchronize_quick_settings(previous, settings_);
    }
    if (draft.clear_history_pending()) { history_.clear(); wheel_.release_unused_cache(); }
    quick_settings_draft_.reset();
    return true;
}

bool AppHost::return_to_clipboard_wheel() {
    const auto capacity = static_cast<std::size_t>(settings_.wheel.sector_count - (settings_.wheel.quick_copy ? 1 : 0));
    const auto entries = history_.snapshot_for_wheel(capacity);
    const bool shown = wheel_.show_clipboard_slots(smk::core::build_wheel_slots(entries,
        settings_.wheel.sector_count, settings_.wheel.quick_copy), settings_);
    if (!shown) cancel_wheel_no_action();
    return shown;
}

void AppHost::toggle_selected_lock() {
    const auto* selected = wheel_.selected_entry();
    if (!selected || selected->is_quick_copy) return;
    const bool locked = !selected->is_locked;
    lock_changed_ = history_.toggle_lock(selected->id);
    if (lock_changed_) (void)wheel_.refresh_selected_lock(locked);
}

void AppHost::toggle_enabled() {
    synchronize_input_pause();
    enabled_ = !enabled_;
    if (enabled_) smk::windows::keyboard_input().resume();
    else {
        smk::windows::keyboard_input().pause();
        synchronize_input_pause();
    }
    settings_.mouse.middle_button_capture_enabled = enabled_;
    if (mouse_hook_) {
        mouse_hook_->set_enabled(enabled_);
        if (enabled_) mouse_hook_->retry_now();
    }
    tray_.set_enabled(enabled_);
    std::wstring ignored;
    (void)settings_store_.save(settings_, ignored);
}

void AppHost::synchronize_input_pause() {
    const auto input_generation = smk::windows::keyboard_input().generation();
    if ((input_generation & 1) == 0 || observed_pause_generation_ == input_generation) return;
    observed_pause_generation_ = input_generation;
    const bool was_enabled = enabled_;
    enabled_ = false;
    settings_.mouse.middle_button_capture_enabled = false;
    if (mouse_hook_) mouse_hook_->set_enabled(false);
    cancel_wheel_no_action();
    settings_window_.cancel_input_for_reset();
    if (clipboard_) clipboard_->cancel_pending_paste();
    if (extended_actions_) extended_actions_->cancel_pending();
    tray_.set_enabled(false);
    if (was_enabled) {
        std::wstring error;
        (void)settings_store_.save(settings_, error);
    }
    SMK_DIAGNOSTIC_EVENT("input.emergency_pause", std::format(
        L"generation={} pending_releases={}", input_generation,
        smk::windows::keyboard_input().pending_release_count()));
}

void AppHost::show_settings() { settings_window_.show(settings_); }

std::optional<smk::core::AppSettings> AppHost::save_settings(const smk::core::AppSettings& settings) {
    synchronize_input_pause();
    const auto previous = settings_;
    auto accepted = settings;
    // 设置草稿可能在急停前打开，保存其他选项不得顺带重新激活中键捕获。
    accepted.mouse.middle_button_capture_enabled = enabled_;
    smk::core::normalize_settings(accepted);
    std::wstring error;
    std::wstring warning;
    const bool auto_start_changed = accepted.auto_start_enabled != previous.auto_start_enabled;
    bool auto_start_applied = false;
    if (auto_start_changed) {
        auto_start_applied = smk::windows::apply_auto_start(
            accepted.auto_start_enabled, executable_path(), error);
        if (!auto_start_applied) {
            accepted.auto_start_enabled = previous.auto_start_enabled;
            warning = error;
        }
    }

    if (!settings_store_.save(accepted, error)) {
        if (auto_start_applied) {
            std::wstring rollback_error;
            (void)smk::windows::apply_auto_start(previous.auto_start_enabled, executable_path(), rollback_error);
        }
        MessageBoxW(nullptr, error.c_str(), L"超级中键", MB_OK | MB_ICONERROR);
        return std::nullopt;
    }

    settings_ = accepted;
    enabled_ = settings_.mouse.middle_button_capture_enabled;
    clipboard_->set_capture_images(settings_.clipboard.capture_images);
    clipboard_->set_clean_spreadsheet_plain_text(settings_.clipboard.clean_spreadsheet_plain_text,
        settings_.clipboard.clean_spreadsheet_line_breaks);
    if (updater_) updater_->set_acceleration(settings_.update.use_acceleration_nodes);
    tray_.set_enabled(enabled_);
    if (settings_.run_as_administrator_enabled != smk::windows::is_administrator()) {
        SMK_DIAGNOSTIC_EVENT("elevation.setting_changed", std::format(
            L"requested={} previous_setting={} current_process_elevated={}",
            settings_.run_as_administrator_enabled, previous.run_as_administrator_enabled,
            smk::windows::is_administrator()));
        if (!smk::windows::restart_with_privilege(settings_.run_as_administrator_enabled, error)) {
            settings_.run_as_administrator_enabled = previous.run_as_administrator_enabled;
            std::wstring ignored;
            (void)settings_store_.save(settings_, ignored);
            MessageBoxW(nullptr, error.c_str(), L"超级中键", MB_OK | MB_ICONWARNING);
            accepted = settings_;
        } else {
            cancel_wheel_no_action();
            if (mouse_hook_) mouse_hook_->suspend();
            PostQuitMessage(0);
        }
    }
    if (!warning.empty()) MessageBoxW(nullptr, warning.c_str(), L"超级中键", MB_OK | MB_ICONWARNING);
    return accepted;
}

std::wstring AppHost::executable_path() {
    std::wstring path(32'768, L'\0');
    const DWORD count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(count);
    return path;
}

void AppHost::send_ctrl_c(smk::windows::InputGeneration generation) {
    constexpr std::array<WORD, 2> keys{VK_CONTROL, 'C'};
    [[maybe_unused]] const bool sent = smk::windows::keyboard_input().send_chord(keys, generation);
    SMK_DIAGNOSTIC_EVENT("input.quick_copy", std::format(L"generation={} success={}", generation, sent));
}

bool AppHost::write_update_health_marker(const std::vector<std::wstring>& arguments) {
    const auto marker = argument_value(arguments, L"--update-health");
    if (!marker) return false;
    try {
        const std::filesystem::path path(*marker);
        if (!path.is_absolute() || path.parent_path().empty()) return false;
        std::filesystem::create_directories(path.parent_path());
        const auto temporary = path.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId());
        HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        const auto text = utf8(kVersionText);
        DWORD written{};
        const bool ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
        FlushFileBuffers(file);
        CloseHandle(file);
        if (!ok || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(temporary.c_str());
            return false;
        }
        return true;
    } catch (...) { return false; }
}

int AppHost::verify_release_bundle(HINSTANCE instance) {
    HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(201), RT_RCDATA);
    if (!resource) return 10;
    HGLOBAL loaded = LoadResource(instance, resource);
    if (!loaded) return 10;
    const DWORD size = SizeofResource(instance, resource);
    const auto* bytes = static_cast<const std::byte*>(LockResource(loaded));
    if (!bytes || size < 128 || std::to_integer<unsigned char>(bytes[0]) != 'M' ||
        std::to_integer<unsigned char>(bytes[1]) != 'Z') return 11;
    std::uint32_t pe_offset{};
    std::memcpy(&pe_offset, bytes + 0x3c, sizeof(pe_offset));
    if (pe_offset > size - 24) return 12;
    std::uint32_t signature{};
    std::memcpy(&signature, bytes + pe_offset, sizeof(signature));
    std::uint16_t machine{}, sections{}, optional_size{};
    std::memcpy(&machine, bytes + pe_offset + 4, sizeof(machine));
    std::memcpy(&sections, bytes + pe_offset + 6, sizeof(sections));
    std::memcpy(&optional_size, bytes + pe_offset + 20, sizeof(optional_size));
    if (signature != 0x00004550 || machine != IMAGE_FILE_MACHINE_AMD64 || sections == 0 || sections > 96 || optional_size == 0) return 13;
    const std::uint64_t section_table = static_cast<std::uint64_t>(pe_offset) + 24 + optional_size;
    if (section_table + static_cast<std::uint64_t>(sections) * 40 > size) return 14;
    for (std::uint16_t index = 0; index < sections; ++index) {
        std::uint32_t raw_size{}, raw_offset{};
        const auto offset = section_table + static_cast<std::uint64_t>(index) * 40;
        std::memcpy(&raw_size, bytes + offset + 16, sizeof(raw_size));
        std::memcpy(&raw_offset, bytes + offset + 20, sizeof(raw_offset));
        if (raw_size && (!raw_offset || static_cast<std::uint64_t>(raw_offset) + raw_size > size)) return 15;
    }
    return 0;
}

} // namespace smk::app
