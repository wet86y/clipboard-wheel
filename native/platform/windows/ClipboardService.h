#pragma once

#include "core/ClipboardHistory.h"
#include "core/PastePolicy.h"
#include "platform/windows/KeyboardInput.h"
#include "platform/windows/ImageClipboardPayload.h"

#include <windows.h>
#include <objidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <functional>
#include <optional>
#include <mutex>
#include <thread>
#include <string_view>

namespace smk::windows {

class ClipboardUpdateCoalescer final {
public:
    static constexpr ULONGLONG kQuietPeriodMs = 40;
    static constexpr ULONGLONG kImageQuietPeriodMs = 120;

    void note_update(ULONGLONG now, ULONGLONG quiet_period_ms = kQuietPeriodMs) noexcept {
        pending_ = true;
        quiet_period_ms_ = quiet_period_ms;
        due_at_ = now + quiet_period_ms_;
    }
    [[nodiscard]] bool consume_if_ready(ULONGLONG now) noexcept {
        if (!pending_ || now < due_at_) return false;
        pending_ = false;
        return true;
    }
    [[nodiscard]] UINT remaining_ms(ULONGLONG now) const noexcept {
        if (!pending_ || now >= due_at_) return 1;
        return static_cast<UINT>(std::min<ULONGLONG>(due_at_ - now, USER_TIMER_MAXIMUM));
    }
    void cancel() noexcept { pending_ = false; due_at_ = 0; }
    [[nodiscard]] bool pending() const noexcept { return pending_; }
    [[nodiscard]] ULONGLONG quiet_period_ms() const noexcept { return quiet_period_ms_; }

private:
    bool pending_ = false;
    ULONGLONG due_at_ = 0;
    ULONGLONG quiet_period_ms_ = kQuietPeriodMs;
};

class ClipboardCaptureRetryState final {
public:
    static constexpr unsigned kMaximumAttempts = 6;

    [[nodiscard]] std::uint64_t begin() noexcept {
        attempt_ = 1;
        return ++generation_;
    }
    [[nodiscard]] bool advance(std::uint64_t generation) noexcept {
        if (generation != generation_ || attempt_ >= kMaximumAttempts) return false;
        ++attempt_;
        return true;
    }
    void cancel() noexcept { ++generation_; attempt_ = 0; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] unsigned attempt() const noexcept { return attempt_; }
    [[nodiscard]] UINT delay_ms() const noexcept {
        // 六次尝试之间依次等待 100、200、400、500、500 毫秒，给唤醒后的来源留出准备时间。
        return std::min(500U, 100U << std::min(3U, attempt_ > 0 ? attempt_ - 1 : 0));
    }

private:
    std::uint64_t generation_ = 0;
    unsigned attempt_ = 0;
};

struct ClipboardCaptureSource {
    std::function<HRESULT(IDataObject**)> read; // 捕获取数入口；默认读取系统 OLE（对象链接与嵌入）剪贴板。
    std::function<DWORD()> sequence; // 当前剪贴板序列号；零表示无法确定。
    std::function<bool()> contains_image; // 当前是否公布了图片格式；允许测试使用独立内存来源。
    bool background_read = false; // 系统取数始终后台执行，注入来源仅在独立创建数据对象时显式启用。
};

enum class ClipboardCapturePauseReason : unsigned {
    session = 1, // 锁屏或会话断开。
    power = 2, // 睡眠或休眠。
    disconnected = 4, // 控制台或远程连接断开，与锁屏状态独立。
};

[[nodiscard]] inline bool should_capture_as_image(const smk::core::ClipboardEntry& entry) noexcept {
    return entry.has_image() && !entry.looks_like_spreadsheet;
}

// 只复用仍对应同一次复制的原始图片剪贴板，保留无法物化的应用私有格式。
[[nodiscard]] inline bool can_reuse_current_image_clipboard(
    const smk::core::ClipboardEntry& entry, DWORD current_sequence) noexcept {
    return entry.is_image_content && entry.source_clipboard_sequence != 0
        && entry.source_clipboard_sequence == current_sequence;
}

[[nodiscard]] inline bool should_retry_clipboard_flush(HRESULT result, unsigned attempt) noexcept {
    return attempt < 6 && (result == CLIPBRD_E_CANT_OPEN || result == CLIPBRD_E_CANT_CLOSE);
}

class ClipboardService final {
public:
    using ChangedCallback = std::function<void()>;

    ClipboardService(smk::core::ClipboardHistory& history, ChangedCallback changed, bool capture_images,
        ClipboardCaptureSource capture_source = {});
    ~ClipboardService();
    ClipboardService(const ClipboardService&) = delete;
    ClipboardService& operator=(const ClipboardService&) = delete;

    bool start(HINSTANCE instance);
    void stop(DWORD timeout_ms = 5000);
    void set_capture_images(bool enabled) noexcept;
    void suspend_capture(ClipboardCapturePauseReason reason = ClipboardCapturePauseReason::session) noexcept;
    void resume_capture(ClipboardCapturePauseReason reason = ClipboardCapturePauseReason::session) noexcept;
    void set_clean_spreadsheet_plain_text(bool enabled, bool remove_line_breaks = false) noexcept {
        clean_spreadsheet_plain_text_ = enabled;
        clean_spreadsheet_line_breaks_ = enabled && remove_line_breaks;
    }
    bool capture_current(); // 返回已排队或同步捕获成功，最终提交仍通过历史变化通知。
    bool paste_entry(const smk::core::ClipboardEntry& entry, smk::core::PasteMode mode,
        InputGeneration generation = keyboard_input().generation());
    void cancel_pending_paste(); // 急停时取消两阶段粘贴，并按需恢复尚未粘贴的剪贴板。
    [[nodiscard]] static std::optional<smk::core::ClipboardEntry> create_entry_from_data_object(
        IDataObject* data, bool capture_images, ImageReadDiagnostics* diagnostics = nullptr,
        std::stop_token cancellation = {});

private:
    enum class CaptureAttempt { captured, queued, unavailable, busy }; // 捕获结果，包括异步排队。
    struct CaptureTask { // 单个捕获请求，只携带值和取消令牌。
        std::uint64_t generation; // 捕获代次。
        DWORD sequence; // 开始读取前的剪贴板序列。
        bool capture_images; // 请求时图片开关。
        bool expects_image; // 系统公布了图片格式。
        std::stop_token cancellation; // 取消后停止后续昂贵处理。
    };
    struct CaptureResult { // 仅包含独立拥有的物化数据，不传递原始接口指针。
        CaptureTask task; // 原申请，供提交前检查序列、代次和开关。
        HRESULT status = E_FAIL; // 数据对象获取结果。
        ImageReadDiagnostics diagnostics; // 格式存在性与可否重试等诊断。
        std::optional<smk::core::ClipboardEntry> entry; // 完成物化后待提交的历史条目。
    };
    struct CaptureWorker; // 后台单线程单元，超时退出时仅保留工作线程独立状态。
    static CaptureResult read_capture(const ClipboardCaptureSource& source, CaptureTask task) noexcept;
    CaptureAttempt finish_capture(CaptureResult result);
    bool start_worker();
    void stop_worker(DWORD timeout_ms) noexcept;

    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    static std::wstring read_text_format(IDataObject* data, CLIPFORMAT format, bool unicode,
        UINT code_page = CP_UTF8);
    static std::wstring make_id();
    CaptureAttempt capture_current_once();
    void schedule_capture_retry();
    void cancel_capture_requests() noexcept; // 使旧捕获代次及所有捕获定时器失效。
    [[nodiscard]] bool owns_current_clipboard() const noexcept;
    bool attempt_pending_paste();
    void fail_pending_paste(std::wstring_view stage, DWORD error = ERROR_SUCCESS) noexcept;
    void restore_original_clipboard() noexcept;
    bool clipboard_already_has_plain_text(const smk::core::ClipboardEntry& entry) const;

    HINSTANCE instance_ = nullptr;
    HWND window_ = nullptr;
    smk::core::ClipboardHistory& history_;
    ChangedCallback changed_;
    ClipboardCaptureSource capture_source_; // 捕获专用系统访问入口，不改变粘贴及原始对象回放路径。
    std::shared_ptr<CaptureWorker> worker_; // 任务和结果各一个槽位。
    std::thread worker_thread_; // 仅负责实时读取，不处理粘贴和键盘输入。
    std::uint64_t scheduled_clear_generation_ = 0; // 请求发起时清空历史的代次。
    bool capture_images_ = false;
    bool clean_spreadsheet_plain_text_ = false;
    bool clean_spreadsheet_line_breaks_ = false; // 换行清洗，仅在父清洗开关开启时生效。
    std::optional<smk::core::ClipboardEntry> pending_entry_;
    smk::core::PasteMode pending_mode_ = smk::core::PasteMode::smart;
    smk::core::ClipboardText pending_plain_text_; // 已清洗或与原文共享的粘贴内容。
    ULONGLONG pending_started_ = 0;
    HWND paste_target_ = nullptr;
    InputGeneration pending_input_generation_ = 0; // 发起粘贴时的输入代次。
    DWORD pending_clipboard_sequence_ = 0; // 发出粘贴按键前再次核对的剪贴板序列号。
    bool clipboard_replaced_ = false;
    bool original_clipboard_was_owned_ = false; // 粘贴前的剪贴板是否由本程序写入。
    bool original_clipboard_was_complete_ = false; // 粘贴前的内容是否已完整捕获。
    ULONGLONG suppress_capture_until_ = 0;
    ClipboardUpdateCoalescer capture_coalescer_;
    ClipboardCaptureRetryState capture_retry_state_;
    std::uint64_t scheduled_capture_generation_ = 0;
    DWORD scheduled_capture_sequence_ = 0; // 待重试的剪贴板序列号，避免旧任务读取新复制内容。
    DWORD last_complete_capture_sequence_ = 0; // 最近完整捕获的序列号，唤醒时避免旧内容重复置顶。
    bool capture_suspended_ = false; // 会话不可用时暂停读取。
    unsigned capture_pause_reasons_ = 0; // 尚未解除的会话和电源暂停原因位集合。
    bool capture_in_progress_ = false; // OLE（对象链接与嵌入）泵消息时禁止递归读取。
    ULONGLONG capture_retry_due_at_ = 0; // 当前重试的有效到期时刻，零表示未安排。
    std::uint64_t recovery_clear_generation_ = 0; // 安排恢复补读时的清空代次。
    ULONGLONG capture_recovery_due_at_ = 0; // 当前恢复补读的有效到期时刻，过滤取消后残留的消息。
    Microsoft::WRL::ComPtr<IDataObject> owned_clipboard_;
    Microsoft::WRL::ComPtr<IDataObject> original_clipboard_;
};

} // namespace smk::windows
