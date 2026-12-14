#include "platform/windows/HotkeyCaptureHook.h"
#include "platform/windows/KeyboardInput.h"

namespace smk::windows {

HotkeyCaptureDecision HotkeyCaptureFilter::handle(
    WPARAM message,
    UINT virtual_key,
    UINT scan_code,
    DWORD flags,
    bool target_foreground,
    ULONG_PTR extra_info) noexcept {
    const bool key_down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    const bool key_up = message == WM_KEYUP || message == WM_SYSKEYUP;
    if (!key_down && !key_up) return {};
    if (is_emergency_reset_key(virtual_key)) return {};
    // 改键工具转发的徽标键也要在前台录制时截断，避免开始菜单抢走焦点。
    // 本程序发送的组合键及补偿释放始终透传。
    const bool win = virtual_key == VK_LWIN || virtual_key == VK_RWIN;
    if ((flags & LLKHF_INJECTED) && (!win || extra_info == kInputMarker)) return {};

    const bool in_range = virtual_key < suppressed_keys_.size();
    const bool pending_release = in_range && suppressed_keys_[virtual_key];
    if (!target_foreground && !pending_release) return {};

    if (key_up) {
        if (in_range) suppressed_keys_[virtual_key] = false;
        // 录制前已经透传的按下，必须让对应松开继续透传，避免 Ctrl（控制键）残留。
        return {.suppress = pending_release};
    }

    if (in_range && suppressed_keys_[virtual_key]) return {.suppress = true};
    if (in_range) suppressed_keys_[virtual_key] = true;

    const bool placeholder = virtual_key == VK_PROCESSKEY || virtual_key == VK_PACKET;
    LPARAM key_data = static_cast<LPARAM>((scan_code & 0xffu) << 16);
    if ((flags & LLKHF_EXTENDED) != 0) key_data |= static_cast<LPARAM>(1u << 24);
    return {
        .suppress = true,
        .deliver = !placeholder,
        .virtual_key = virtual_key,
        .key_data = key_data,
    };
}

void HotkeyCaptureFilter::reset() noexcept {
    suppressed_keys_.fill(false);
}

HotkeyCaptureHook* HotkeyCaptureHook::active_hook_ = nullptr;

HotkeyCaptureHook::~HotkeyCaptureHook() { stop(); }

bool HotkeyCaptureHook::start(HWND target, UINT delivery_message, DWORD* error) noexcept {
    stop();
    if (!IsWindow(target) || delivery_message < WM_APP) {
        if (error) *error = ERROR_INVALID_PARAMETER;
        return false;
    }
    if (active_hook_ && active_hook_ != this) {
        if (error) *error = ERROR_BUSY;
        return false;
    }

    target_ = target;
    delivery_message_ = delivery_message;
    filter_.reset();
    active_hook_ = this;
    hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, hook_proc, GetModuleHandleW(nullptr), 0);
    if (!hook_) {
        const DWORD hook_error = GetLastError();
        active_hook_ = nullptr;
        target_ = nullptr;
        delivery_message_ = 0;
        if (error) *error = hook_error;
        return false;
    }
    if (error) *error = ERROR_SUCCESS;
    return true;
}

void HotkeyCaptureHook::stop() noexcept {
    if (hook_) UnhookWindowsHookEx(hook_);
    hook_ = nullptr;
    target_ = nullptr;
    delivery_message_ = 0;
    filter_.reset();
    if (active_hook_ == this) active_hook_ = nullptr;
}

LRESULT CALLBACK HotkeyCaptureHook::hook_proc(int code, WPARAM wparam, LPARAM lparam) {
    if (code < 0 || !active_hook_ || !active_hook_->hook_)
        return CallNextHookEx(nullptr, code, wparam, lparam);

    const auto* event = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
    const HWND foreground = GetForegroundWindow();
    const HWND target_root = GetAncestor(active_hook_->target_, GA_ROOT);
    const bool target_foreground = foreground && target_root
        && GetAncestor(foreground, GA_ROOT) == target_root;
    const auto decision = active_hook_->filter_.handle(
        wparam, event->vkCode, event->scanCode, event->flags, target_foreground, event->dwExtraInfo);
    if (decision.suppress && !(event->flags & LLKHF_INJECTED)) keyboard_input().observe_suppressed_key(
        event->vkCode, wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN);
    if (decision.deliver && IsWindow(active_hook_->target_)) {
        (void)PostMessageW(active_hook_->target_, active_hook_->delivery_message_,
            decision.virtual_key, decision.key_data);
    }
    if (decision.suppress) return 1;
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

} // namespace smk::windows
