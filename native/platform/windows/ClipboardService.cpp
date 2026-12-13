#include "platform/windows/ClipboardService.h"

#include "core/PastePolicy.h"
#include "platform/windows/ImageClipboardPayload.h"
#include "platform/windows/NativeClipboardPayload.h"
#include "platform/windows/DiagnosticLog.h"

#include <objidl.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <memory>
#include <format>
#include <utility>
#include <vector>

namespace smk::windows {
namespace {

constexpr wchar_t kWindowClass[] = L"SuperMiddleKeyNativeClipboardListener";
constexpr UINT kCapturedMessage = WM_APP + 42; // 后台捕获结果就绪。
constexpr UINT kAttemptPasteMessage = WM_APP + 41;
constexpr UINT_PTR kRetryTimer = 1;
constexpr UINT_PTR kSendPasteTimer = 2;
constexpr UINT_PTR kCaptureTimer = 3;
constexpr UINT_PTR kCaptureRetryTimer = 4;
constexpr UINT_PTR kCaptureRecoveryTimer = 5; // 解锁或唤醒后的补读定时器。
constexpr UINT kRetryIntervalMs = 20;
constexpr UINT kCaptureRecoveryDelayMs = 300;
constexpr DWORD kClipboardFlushRetryIntervalMs = 50;
constexpr ULONGLONG kRetryTimeoutMs = 1500;

bool contains_ignore_case(std::wstring_view value, std::wstring_view token) noexcept {
    if (token.empty()) return true;
    for (std::size_t index = 0; index + token.size() <= value.size(); ++index) {
        bool match = true;
        for (std::size_t offset = 0; offset < token.size(); ++offset) {
            if (std::towlower(value[index + offset]) != std::towlower(token[offset])) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}

bool clipboard_has_image_format() {
    if (IsClipboardFormatAvailable(CF_DIBV5) || IsClipboardFormatAvailable(CF_DIB)
        || IsClipboardFormatAvailable(CF_BITMAP)) return true;
    constexpr std::array<const wchar_t*, 12> encoded_names{L"PNG", L"image/png", L"JFIF", L"JPEG", L"JPG",
        L"image/jpeg", L"image/jpg", L"GIF", L"image/gif", L"BMP", L"image/bmp", L"Bitmap"};
    return std::any_of(encoded_names.begin(), encoded_names.end(), [](const wchar_t* name) {
        return IsClipboardFormatAvailable(RegisterClipboardFormatW(name)) != FALSE;
    });
}

std::wstring decode_text_bytes(const void* memory, std::size_t byte_count, bool unicode, UINT code_page) {
    if (!memory || !byte_count) return {};
    if (unicode) {
        const auto count = byte_count / sizeof(wchar_t);
        const auto* text = static_cast<const wchar_t*>(memory);
        return std::wstring(text, std::find(text, text + count, L'\0'));
    }
    const auto* bytes = static_cast<const char*>(memory);
    const auto* end = std::find(bytes, bytes + byte_count, '\0');
    if (end - bytes > INT_MAX) return {};
    const auto length = static_cast<int>(end - bytes);
    if (!length) return {};
    int chars = MultiByteToWideChar(code_page, code_page == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0,
        bytes, length, nullptr, 0);
    UINT effective_page = code_page;
    if (chars <= 0 && code_page == CP_UTF8) {
        effective_page = CP_ACP;
        chars = MultiByteToWideChar(effective_page, 0, bytes, length, nullptr, 0);
    }
    std::wstring result(static_cast<std::size_t>(std::max(0, chars)), L'\0');
    if (chars > 0) MultiByteToWideChar(effective_page, 0, bytes, length, result.data(), chars);
    return result;
}

std::wstring read_hglobal_text(HGLOBAL handle, bool unicode, UINT code_page) {
    if (!handle) return {};
    const void* memory = GlobalLock(handle);
    if (!memory) return {};
    struct Unlock { HGLOBAL handle; ~Unlock() { GlobalUnlock(handle); } } unlock{handle};
    return decode_text_bytes(memory, GlobalSize(handle), unicode, code_page);
}

std::wstring read_stream_text(IStream* stream, bool unicode, UINT code_page) {
    if (!stream) return {};
    constexpr std::size_t kMaximumBytes = 32U * 1024U * 1024U;
    LARGE_INTEGER zero{};
    (void)stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    std::vector<char> bytes;
    std::array<char, 4096> buffer{};
    for (;;) {
        ULONG read = 0;
        const HRESULT result = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &read);
        if (FAILED(result) || read > buffer.size() || bytes.size() + read > kMaximumBytes) return {};
        bytes.insert(bytes.end(), buffer.data(), buffer.data() + read);
        if (result == S_FALSE || read == 0) break;
    }
    return decode_text_bytes(bytes.data(), bytes.size(), unicode, code_page);
}

bool send_ctrl_v(InputGeneration generation) {
    constexpr std::array<WORD, 2> keys{VK_CONTROL, 'V'};
    return keyboard_input().send_chord(keys, generation);
}

} // namespace

// 后台取数与界面之间各有一个可替换的槽位。关闭后不再持有服务、窗口或历史的引用。
struct ClipboardService::CaptureWorker {
    std::mutex mutex; // 只保护请求和投递，不在持锁时访问外部来源。
    HWND window = nullptr; // 仅在持锁时访问，停止前解除绑定。
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr); // 新请求或停止。
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr); // 线程已退出取数循环。
    ClipboardCaptureSource source; // 由工作线程独立取得和释放数据对象。
    std::stop_source cancellation; // 当前请求的停止源。
    std::optional<CaptureTask> pending; // 仍在队列中的最新申请。
    std::optional<CaptureResult> ready; // 已完成的独立物化结果。

    ~CaptureWorker() {
        if (wake) CloseHandle(wake);
        if (done) CloseHandle(done);
    }

    void run() {
        const HRESULT initialized = OleInitialize(nullptr);
        struct ApartmentGuard { bool active; ~ApartmentGuard() { if (active) OleUninitialize(); } } guard{SUCCEEDED(initialized)};
        for (;;) {
            const DWORD status = MsgWaitForMultipleObjectsEx(1, &wake, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (status == WAIT_OBJECT_0 + 1) {
                MSG message{};
                for (unsigned i = 0; i != 32 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i) {
                    if (message.message == WM_QUIT) return;
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
                continue;
            }
            if (status != WAIT_OBJECT_0) return;
            std::optional<CaptureTask> task;
            {
                std::scoped_lock lock(mutex);
                if (!window) return;
                task.swap(pending);
            }
            if (!task || task->cancellation.stop_requested()) continue;
            auto result = SUCCEEDED(initialized) ? read_capture(source, *task) : CaptureResult{*task, initialized};
            std::scoped_lock lock(mutex);
            if (!window) return;
            if (task->cancellation.stop_requested()) continue;
            ready = std::move(result);
            // 不把堆指针放入消息，退出与消息投递失败均由共享状态回收。
            if (!PostMessageW(window, kCapturedMessage, 0, 0)) ready.reset();
        }
    }
};

bool ClipboardService::start_worker() {
    if (!capture_source_.background_read) return true;
    try {
        auto state = std::make_shared<CaptureWorker>();
        if (!state->wake || !state->done) return false;
        state->window = window_;
        state->source.read = capture_source_.read;
        worker_thread_ = std::thread([state] {
            try { state->run(); }
            catch (...) { SMK_DIAGNOSTIC_EVENT("clipboard.worker", L"stage=exception"); }
            SetEvent(state->done);
        });
        worker_ = std::move(state);
        return true;
    } catch (...) { return false; }
}

void ClipboardService::stop_worker(DWORD timeout_ms) noexcept {
    if (!worker_) return;
    {
        std::scoped_lock lock(worker_->mutex);
        worker_->window = nullptr;
        worker_->cancellation.request_stop();
        worker_->pending.reset();
        worker_->ready.reset();
        SetEvent(worker_->wake);
    }
    // 外部来源可能在不可中断的同步调用中；线程不捕获 this，超时后不会回写已析构对象。
    if (WaitForSingleObject(worker_->done, timeout_ms) == WAIT_OBJECT_0) worker_thread_.join();
    else worker_thread_.detach();
    worker_.reset();
}

ClipboardService::ClipboardService(smk::core::ClipboardHistory& history, ChangedCallback changed, bool capture_images,
    ClipboardCaptureSource capture_source)
    : history_(history), changed_(std::move(changed)), capture_source_(std::move(capture_source)),
      capture_images_(capture_images) {
    if (!capture_source_.read) {
        capture_source_.background_read = true;
        capture_source_.read = [](IDataObject** data) { return OleGetClipboard(data); };
    }
    if (!capture_source_.sequence) capture_source_.sequence = [] { return GetClipboardSequenceNumber(); };
    if (!capture_source_.contains_image) capture_source_.contains_image = clipboard_has_image_format;
}

ClipboardService::~ClipboardService() { stop(); }

bool ClipboardService::start(HINSTANCE instance) {
    instance_ = instance;
    WNDCLASSEXW window_class{sizeof(window_class)};
    window_class.hInstance = instance;
    window_class.lpfnWndProc = window_proc;
    window_class.lpszClassName = kWindowClass;
    RegisterClassExW(&window_class);
    window_ = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
    if (!window_) return false;
    return AddClipboardFormatListener(window_) != FALSE && start_worker();
}

void ClipboardService::cancel_capture_requests() noexcept {
    if (worker_) {
        std::scoped_lock lock(worker_->mutex);
        worker_->cancellation.request_stop();
        worker_->pending.reset();
        worker_->ready.reset();
    }
    scheduled_clear_generation_ = history_.clear_generation();
    if (window_) {
        KillTimer(window_, kCaptureTimer);
        KillTimer(window_, kCaptureRetryTimer);
        KillTimer(window_, kCaptureRecoveryTimer);
    }
    capture_retry_state_.cancel();
    scheduled_capture_generation_ = capture_retry_state_.generation();
    scheduled_capture_sequence_ = 0;
    capture_retry_due_at_ = 0;
    capture_recovery_due_at_ = 0;
    capture_coalescer_.cancel();
}

bool ClipboardService::owns_current_clipboard() const noexcept {
    return owned_clipboard_ && OleIsCurrentClipboard(owned_clipboard_.Get()) == S_OK;
}

void ClipboardService::set_capture_images(bool enabled) noexcept {
    if (capture_images_ == enabled) return;
    capture_images_ = enabled;
    if (!enabled) {
        history_.cancel_image_import();
        cancel_capture_requests();
        if (!capture_suspended_) resume_capture();
    }
    if (enabled && !capture_suspended_ && capture_source_.contains_image()) {
        last_complete_capture_sequence_ = 0;
        resume_capture();
    }
}

void ClipboardService::suspend_capture(ClipboardCapturePauseReason reason) noexcept {
    capture_pause_reasons_ |= static_cast<unsigned>(reason);
    capture_suspended_ = true;
    cancel_capture_requests();
    SMK_DIAGNOSTIC_EVENT("clipboard.capture_suspended", L"reason=session_or_power");
}

void ClipboardService::resume_capture(ClipboardCapturePauseReason reason) noexcept {
    capture_pause_reasons_ &= ~static_cast<unsigned>(reason);
    capture_suspended_ = capture_pause_reasons_ != 0;
    if (!window_ || capture_suspended_) return;
    // 重复的自动唤醒和用户解锁通知合并为一次补读，不在系统广播栈内调用来源程序。
    recovery_clear_generation_ = history_.clear_generation();
    capture_recovery_due_at_ = GetTickCount64() + kCaptureRecoveryDelayMs;
    if (!SetTimer(window_, kCaptureRecoveryTimer, kCaptureRecoveryDelayMs, nullptr)) {
        capture_recovery_due_at_ = 0;
        SMK_DIAGNOSTIC_EVENT("clipboard.capture_recovery_failed", std::format(L"stage=timer error={}", GetLastError()));
    }
}

void ClipboardService::stop(DWORD timeout_ms) {
    const auto deadline = GetTickCount64() + timeout_ms;
    stop_worker(timeout_ms);
    if (window_) {
        KillTimer(window_, kRetryTimer);
        KillTimer(window_, kSendPasteTimer);
        cancel_capture_requests();
        RemoveClipboardFormatListener(window_);
        if (pending_entry_ || clipboard_replaced_) fail_pending_paste(L"shutdown");
        DestroyWindow(window_);
        window_ = nullptr;
    }
    if (owned_clipboard_) {
        HRESULT flush_result = S_FALSE;
        for (unsigned attempt = 1; attempt <= 6; ++attempt) {
            if (OleIsCurrentClipboard(owned_clipboard_.Get()) != S_OK) break;
            flush_result = OleFlushClipboard();
            if (SUCCEEDED(flush_result) || !should_retry_clipboard_flush(flush_result, attempt)) break;
            if (GetTickCount64() + kClipboardFlushRetryIntervalMs >= deadline) break;
            Sleep(kClipboardFlushRetryIntervalMs);
        }
        if (FAILED(flush_result)) {
            SMK_DIAGNOSTIC_EVENT("clipboard.flush_failed",
                std::format(L"hr=0x{:08X}", static_cast<unsigned>(flush_result)));
        }
    }
    owned_clipboard_.Reset();
}

LRESULT CALLBACK ClipboardService::window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<ClipboardService*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        self = static_cast<ClipboardService*>(create->lpCreateParams);
        self->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) return DefWindowProcW(window, message, wparam, lparam);
    try { return self->handle_message(message, wparam, lparam); }
    catch (...) {
        self->cancel_capture_requests();
        self->cancel_pending_paste();
        SMK_DIAGNOSTIC_EVENT("clipboard.window", L"stage=exception");
        return 0;
    }
}

LRESULT ClipboardService::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    if ((pending_entry_ || paste_target_ || clipboard_replaced_)
        && !keyboard_input().accepts(pending_input_generation_)) cancel_pending_paste();
    if (message == kCapturedMessage && worker_) {
        std::optional<CaptureResult> reply;
        {
            std::scoped_lock lock(worker_->mutex);
            reply.swap(worker_->ready);
        }
        if (reply && finish_capture(std::move(*reply)) == CaptureAttempt::busy) schedule_capture_retry();
        return 0;
    }
    if (message == WM_CLIPBOARDUPDATE) {
        const bool recovery_pending = capture_recovery_due_at_ != 0;
        cancel_capture_requests();
        scheduled_capture_generation_ = capture_retry_state_.begin();
        scheduled_capture_sequence_ = capture_source_.sequence();
        const ULONGLONG now = GetTickCount64();
        if (!capture_suspended_ && now >= suppress_capture_until_ && !owns_current_clipboard()) {
            const ULONGLONG quiet_period = capture_images_ && capture_source_.contains_image()
                ? ClipboardUpdateCoalescer::kImageQuietPeriodMs
                : ClipboardUpdateCoalescer::kQuietPeriodMs;
            capture_coalescer_.note_update(now, quiet_period);
            if (!SetTimer(window_, kCaptureTimer,
                    static_cast<UINT>(quiet_period), nullptr)) {
                capture_coalescer_.cancel();
                if (capture_current_once() == CaptureAttempt::busy) schedule_capture_retry();
            }
        } else {
            capture_coalescer_.cancel();
            // 抑制期内的新通知不能吞掉已安排的会话恢复；补读到期后仍会核对自有剪贴板。
            if (recovery_pending && !capture_suspended_) resume_capture();
        }
        return 0;
    }
    if (message == WM_TIMER && wparam == kCaptureRecoveryTimer) {
        if (!capture_recovery_due_at_ || GetTickCount64() < capture_recovery_due_at_) return 0;
        KillTimer(window_, kCaptureRecoveryTimer);
        capture_recovery_due_at_ = 0;
        if (capture_suspended_ || recovery_clear_generation_ != history_.clear_generation()) return 0;
        const ULONGLONG now = GetTickCount64();
        if (now < suppress_capture_until_ || pending_entry_ || paste_target_ || clipboard_replaced_) {
            resume_capture();
            return 0;
        }
        const DWORD sequence = capture_source_.sequence();
        if (owns_current_clipboard() || (sequence != 0 && sequence == last_complete_capture_sequence_)) return 0;
        SMK_DIAGNOSTIC_EVENT("clipboard.capture_recovery", std::format(L"sequence={}", sequence));
        (void)capture_current();
        return 0;
    }
    if (message == kAttemptPasteMessage) { (void)attempt_pending_paste(); return 0; }
    if (message == WM_TIMER && wparam == kRetryTimer) { (void)attempt_pending_paste(); return 0; }
    if (message == WM_TIMER && wparam == kSendPasteTimer) {
        KillTimer(window_, kSendPasteTimer);
        if (!keyboard_input().accepts(pending_input_generation_)) {
            fail_pending_paste(L"input_cancelled", ERROR_CANCELLED);
        } else if (!paste_target_ || !IsWindow(paste_target_) || GetForegroundWindow() != paste_target_) {
            fail_pending_paste(L"target_changed", ERROR_INVALID_WINDOW_HANDLE);
        // 自有对象的延迟渲染也可能推进序列号；回放时检查所有权，免写入时核对序列。
        } else if (clipboard_replaced_
            ? (!owned_clipboard_ || OleIsCurrentClipboard(owned_clipboard_.Get()) != S_OK)
            : (pending_clipboard_sequence_ != 0 && GetClipboardSequenceNumber() != pending_clipboard_sequence_)) {
            fail_pending_paste(L"clipboard_changed", ERROR_CANCELLED);
        } else if (!send_ctrl_v(pending_input_generation_)) {
            fail_pending_paste(L"send_input", GetLastError());
        } else {
            original_clipboard_.Reset();
            clipboard_replaced_ = false;
            paste_target_ = nullptr;
            pending_clipboard_sequence_ = 0;
        }
        return 0;
    }
    if (message == WM_TIMER && wparam == kCaptureTimer) {
        KillTimer(window_, kCaptureTimer);
        const ULONGLONG now = GetTickCount64();
        if (capture_coalescer_.consume_if_ready(now) && now >= suppress_capture_until_) {
            SMK_DIAGNOSTIC_EVENT("clipboard.capture_coalesced",
                std::format(L"quiet_ms={}", capture_coalescer_.quiet_period_ms()));
            if (capture_current_once() == CaptureAttempt::busy) schedule_capture_retry();
        } else if (capture_coalescer_.pending()) {
            SetTimer(window_, kCaptureTimer, capture_coalescer_.remaining_ms(now), nullptr);
        }
        return 0;
    }
    if (message == WM_TIMER && wparam == kCaptureRetryTimer) {
        if (!capture_retry_due_at_ || GetTickCount64() < capture_retry_due_at_) return 0;
        KillTimer(window_, kCaptureRetryTimer);
        capture_retry_due_at_ = 0;
        if (capture_in_progress_) {
            schedule_capture_retry();
            return 0;
        }
        if (!capture_retry_state_.advance(scheduled_capture_generation_)
            || GetTickCount64() < suppress_capture_until_) return 0;
        if (capture_current_once() == CaptureAttempt::busy) schedule_capture_retry();
        return 0;
    }
    return DefWindowProcW(window_, message, wparam, lparam);
}

std::wstring ClipboardService::read_text_format(IDataObject* data, CLIPFORMAT format, bool unicode, UINT code_page) {
    FORMATETC request{format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL | TYMED_ISTREAM};
    STGMEDIUM medium{};
    if (FAILED(data->GetData(&request, &medium))) return {};
    struct Release { STGMEDIUM& value; ~Release() { ReleaseStgMedium(&value); } } release{medium};
    if (medium.tymed == TYMED_ISTREAM) return read_stream_text(medium.pstm, unicode, code_page);
    if (medium.tymed == TYMED_HGLOBAL) return read_hglobal_text(medium.hGlobal, unicode, code_page);
    return {};
}

std::wstring ClipboardService::make_id() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) return std::to_wstring(GetTickCount64());
    wchar_t text[40]{};
    if (StringFromGUID2(guid, text, static_cast<int>(std::size(text))) == 0)
        return std::to_wstring(GetTickCount64());
    std::wstring result(text);
    std::erase_if(result, [](wchar_t value) { return value == L'{' || value == L'}' || value == L'-'; });
    return result;
}

bool ClipboardService::capture_current() {
    if (!window_ || capture_suspended_) return false;
    cancel_capture_requests();
    scheduled_capture_generation_ = capture_retry_state_.begin();
    scheduled_capture_sequence_ = capture_source_.sequence();
    const auto result = capture_current_once();
    if (result == CaptureAttempt::busy) schedule_capture_retry();
    return result == CaptureAttempt::captured || result == CaptureAttempt::queued;
}

ClipboardService::CaptureAttempt ClipboardService::capture_current_once() {
    if (capture_suspended_ || GetTickCount64() < suppress_capture_until_
        || pending_entry_ || paste_target_ || clipboard_replaced_ || owns_current_clipboard()) return CaptureAttempt::unavailable;
    if (capture_in_progress_) return CaptureAttempt::busy;
    struct CaptureGuard { // 同线程 OLE（对象链接与嵌入）重入保护，所有返回路径均复位。
        bool& active; // 当前是否处于捕获取数中。
        explicit CaptureGuard(bool& value) : active(value) { active = true; }
        ~CaptureGuard() { active = false; }
    } guard(capture_in_progress_);
    const auto generation = scheduled_capture_generation_;
    const bool capture_images = capture_images_;
    const DWORD sequence = capture_source_.sequence();
    if (scheduled_capture_sequence_ != 0 && sequence != scheduled_capture_sequence_) return CaptureAttempt::unavailable;
    const bool expects_image = capture_images && capture_source_.contains_image();
#if defined(SMK_DIAGNOSTICS)
    const HWND owner = GetClipboardOwner();
    DWORD owner_pid = 0;
    if (owner) GetWindowThreadProcessId(owner, &owner_pid);
    SMK_DIAGNOSTIC_EVENT("clipboard.capture_attempt", std::format(
        L"sequence={} attempt={} image_expected={} owner_pid={}", sequence,
        capture_retry_state_.attempt(), expects_image, owner_pid));
#endif
    if (scheduled_clear_generation_ != history_.clear_generation()) return CaptureAttempt::unavailable;
    CaptureTask task{generation, sequence, capture_images, expects_image, {}};
    if (worker_) {
        std::scoped_lock lock(worker_->mutex);
        worker_->cancellation.request_stop();
        worker_->cancellation = std::stop_source{};
        task.cancellation = worker_->cancellation.get_token();
        worker_->pending = task;
        if (SetEvent(worker_->wake)) return CaptureAttempt::queued;
        worker_->pending.reset();
        return CaptureAttempt::busy;
    }
    // 同线程注入来源保留原有重入测试契约。
    return finish_capture(read_capture(capture_source_, task));
}

ClipboardService::CaptureResult ClipboardService::read_capture(
    const ClipboardCaptureSource& source, CaptureTask task) noexcept {
    CaptureResult reply{task};
    try {
        Microsoft::WRL::ComPtr<IDataObject> data;
        reply.status = source.read(data.GetAddressOf());
        if (SUCCEEDED(reply.status) && !data) reply.status = E_POINTER;
        if (SUCCEEDED(reply.status) && !task.cancellation.stop_requested()) {
            reply.entry = create_entry_from_data_object(data.Get(), task.capture_images, &reply.diagnostics, task.cancellation);
        }
    } catch (const std::bad_alloc&) { reply.status = E_OUTOFMEMORY; }
    catch (...) { reply.status = E_FAIL; }
    return reply;
}

ClipboardService::CaptureAttempt ClipboardService::finish_capture(CaptureResult result) {
    auto& [task, clipboard_result, diagnostics, entry] = result;
    const auto& [generation, sequence, capture_images, expects_image, cancellation] = task;
    if (generation != scheduled_capture_generation_ || capture_suspended_ || capture_images != capture_images_
        || cancellation.stop_requested() || scheduled_clear_generation_ != history_.clear_generation()
        || pending_entry_ || paste_target_ || clipboard_replaced_
        || GetTickCount64() < suppress_capture_until_ || owns_current_clipboard()) return CaptureAttempt::unavailable;
    if (FAILED(clipboard_result)) {
        SMK_DIAGNOSTIC_EVENT("clipboard.capture_failed", std::format(
            L"stage=clipboard hr=0x{:08X} sequence={}", static_cast<unsigned>(clipboard_result), sequence));
        return is_retryable_clipboard_error(clipboard_result) ? CaptureAttempt::busy : CaptureAttempt::unavailable;
    }
    const DWORD completed_sequence = capture_source_.sequence();
    // OLE（对象链接与嵌入）取数可能泵消息；复制已变更时重试，避免混用两次内容。
    if (sequence != 0 && completed_sequence != sequence) {
        // 延迟呈现也可能推进序列号；改用新代次并重新等待静默期，不借旧任务直接读取新内容。
        cancel_capture_requests();
        scheduled_capture_generation_ = capture_retry_state_.begin();
        scheduled_capture_sequence_ = completed_sequence;
        const auto quiet_period = capture_images && capture_source_.contains_image()
            ? ClipboardUpdateCoalescer::kImageQuietPeriodMs : ClipboardUpdateCoalescer::kQuietPeriodMs;
        capture_coalescer_.note_update(GetTickCount64(), quiet_period);
        if (!SetTimer(window_, kCaptureTimer, static_cast<UINT>(quiet_period), nullptr)) {
            capture_coalescer_.cancel();
            schedule_capture_retry();
        }
        return CaptureAttempt::unavailable;
    }
    const bool missing_image = capture_images && (!entry || (!entry->looks_like_spreadsheet && !entry->has_image()))
        && (expects_image || diagnostics.image_format_available)
        && (diagnostics.retryable_failure || !diagnostics.image_format_available);
    if (missing_image) {
        SMK_DIAGNOSTIC_EVENT("clipboard.capture_failed", std::format(
            L"stage=image hr=0x{:08X} sequence={} attempt={}", static_cast<unsigned>(diagnostics.last_result),
            completed_sequence, capture_retry_state_.attempt()));
        if (capture_retry_state_.attempt() < ClipboardCaptureRetryState::kMaximumAttempts) return CaptureAttempt::busy;
        SMK_DIAGNOSTIC_EVENT("clipboard.capture_retry_exhausted", std::format(L"sequence={}", completed_sequence));
    }
    if (!entry || generation != scheduled_capture_generation_ || cancellation.stop_requested()
        || scheduled_clear_generation_ != history_.clear_generation()) return CaptureAttempt::unavailable;
    if (entry->is_image_content) entry->source_clipboard_sequence = completed_sequence;
    entry->id = make_id();
    history_.add_or_promote(std::move(*entry));
    if (!missing_image) last_complete_capture_sequence_ = completed_sequence;
    SMK_DIAGNOSTIC_EVENT("clipboard.history", std::format(L"items={} payload_bytes={} over_budget={}",
        history_.entries().size(), history_.payload_bytes(), history_.over_soft_budget()));
    if (changed_) changed_();
    return CaptureAttempt::captured;
}

std::optional<smk::core::ClipboardEntry> ClipboardService::create_entry_from_data_object(
    IDataObject* data, bool capture_images, ImageReadDiagnostics* diagnostics, std::stop_token cancellation) {
    if (diagnostics) *diagnostics = {};
    if (!data || cancellation.stop_requested()) return std::nullopt;
    smk::core::ClipboardEntry entry;
    entry.plain_text = read_text_format(data, CF_UNICODETEXT, true);
    if (cancellation.stop_requested()) return std::nullopt;
    if (entry.plain_text.empty()) entry.plain_text = read_text_format(data, CF_TEXT, false, CP_ACP);
    if (cancellation.stop_requested()) return std::nullopt;
    entry.html_text = read_text_format(data, static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"HTML Format")), false);
    if (cancellation.stop_requested()) return std::nullopt;
    entry.rtf_text = read_text_format(data, static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"Rich Text Format")), false);
    if (cancellation.stop_requested()) return std::nullopt;
    entry.csv_text = read_text_format(data, static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"Csv")), false);
    if (cancellation.stop_requested()) return std::nullopt;
    if (entry.plain_text.str().find(L'\t') != std::wstring::npos) entry.tsv_text = entry.plain_text;
    entry.looks_like_spreadsheet = !entry.csv_text.empty() || !entry.tsv_text.empty()
        || contains_ignore_case(entry.html_text, L"<table");
    entry.looks_like_single_cell = !entry.plain_text.empty() && entry.plain_text.str().find_first_of(L"\t\r\n") == std::wstring::npos;
    if (capture_images && !entry.looks_like_spreadsheet) {
        if (auto image = read_image_payload(data, diagnostics, cancellation)) {
            entry.image_png_bytes = std::make_shared<const std::vector<std::uint8_t>>(std::move(image->png));
            entry.preview_image_png_bytes = image->preview_png == *entry.image_png_bytes
                ? entry.image_png_bytes
                : std::make_shared<const std::vector<std::uint8_t>>(std::move(image->preview_png));
            entry.image_hash = image->sha256;
            entry.normalized_image = true;
            entry.image_width = image->width;
            entry.image_height = image->height;
            SMK_DIAGNOSTIC_EVENT("clipboard.image_capture", std::format(L"width={} height={} png_bytes={} preview_bytes={}",
                image->width, image->height, entry.image_png_bytes->size(),
                entry.preview_image_png_bytes->size()));
        }
    }
    entry.is_image_content = should_capture_as_image(entry);
    if (cancellation.stop_requested()) return std::nullopt;
    if (entry.is_image_content) {
        entry.native_image_payload = capture_native_image_payload(data, {.cancellation = cancellation});
        if (entry.has_native_image_payload()) {
            SMK_DIAGNOSTIC_EVENT("clipboard.native_image_capture",
                std::format(L"formats={} bytes={}", entry.native_image_payload->formats.size(),
                    entry.native_image_payload->total_bytes));
        }
    }
    entry.display_text = entry.is_image_content ? L"[图片]" : entry.plain_text.str().substr(0, std::min<std::size_t>(entry.plain_text.size(), 80));
    if (entry.plain_text.empty() && entry.html_text.empty() && entry.rtf_text.empty()
        && entry.csv_text.empty() && !entry.has_image()) return std::nullopt;
    return entry;
}

void ClipboardService::schedule_capture_retry() {
    if (!window_ || capture_retry_state_.attempt() >= ClipboardCaptureRetryState::kMaximumAttempts
        || scheduled_capture_generation_ != capture_retry_state_.generation()) return;
    const UINT delay = capture_retry_state_.delay_ms();
    capture_retry_due_at_ = GetTickCount64() + delay;
    if (!SetTimer(window_, kCaptureRetryTimer, delay, nullptr)) {
        capture_retry_due_at_ = 0;
        SMK_DIAGNOSTIC_EVENT("clipboard.capture_failed", std::format(L"stage=retry_timer error={}", GetLastError()));
    }
}

bool ClipboardService::paste_entry(const smk::core::ClipboardEntry& entry, smk::core::PasteMode requested,
    InputGeneration generation) {
    if (!window_ || !keyboard_input().accepts(generation)) return false;
    if (pending_entry_ || clipboard_replaced_) fail_pending_paste(L"superseded");
    const HWND target = GetForegroundWindow();
    if (!target || !IsWindow(target)) {
        SMK_DIAGNOSTIC_EVENT("clipboard.paste_failed", L"stage=target_invalid");
        return false;
    }
    pending_entry_ = entry;
    pending_input_generation_ = generation;
    pending_mode_ = smk::core::resolve_paste_mode(entry, requested);
    pending_plain_text_ = smk::core::paste_plain_text(
        entry, clean_spreadsheet_plain_text_, clean_spreadsheet_line_breaks_);
    pending_started_ = GetTickCount64();
    pending_clipboard_sequence_ = 0;
    suppress_capture_until_ = pending_started_ + kRetryTimeoutMs + 250;
    cancel_capture_requests();
    paste_target_ = target;
    clipboard_replaced_ = false;
    original_clipboard_.Reset();
    original_clipboard_was_owned_ = false;
    original_clipboard_was_complete_ = false;
    KillTimer(window_, kCaptureTimer);
    KillTimer(window_, kCaptureRetryTimer);
    if (!PostMessageW(window_, kAttemptPasteMessage, 0, 0)) {
        fail_pending_paste(L"post_attempt", GetLastError());
        return false;
    }
    return true;
}

bool ClipboardService::clipboard_already_has_plain_text(const smk::core::ClipboardEntry& entry) const {
    IDataObject* raw = nullptr;
    if (FAILED(OleGetClipboard(&raw)) || !raw) return false;
    std::unique_ptr<IDataObject, void (*)(IDataObject*)> data(raw, [](IDataObject* value) { value->Release(); });
    const auto current = read_text_format(data.get(), CF_UNICODETEXT, true);
    return smk::core::can_skip_clipboard_write(
        entry, pending_mode_, current, std::wstring_view(pending_plain_text_));
}

bool ClipboardService::attempt_pending_paste() {
    if (!pending_entry_) { KillTimer(window_, kRetryTimer); return false; }
    const auto input_generation = pending_input_generation_;
    const auto entry = *pending_entry_; // OLE（对象链接与嵌入）调用可能泵消息，不能持有待取消草稿的引用。
    const auto mode = pending_mode_;
    const auto plain_text = pending_plain_text_;
    if (!keyboard_input().accepts(input_generation)) {
        fail_pending_paste(L"input_cancelled", ERROR_CANCELLED);
        return false;
    }
    if (!paste_target_ || !IsWindow(paste_target_) || GetForegroundWindow() != paste_target_) {
        fail_pending_paste(L"target_changed", ERROR_INVALID_WINDOW_HANDLE);
        return false;
    }
    const bool requires_formatted = smk::core::requires_formatted_clipboard_payload(
        entry, mode);
    bool written = can_reuse_current_image_clipboard(entry, GetClipboardSequenceNumber())
        || (!requires_formatted && clipboard_already_has_plain_text(entry));
    if (!keyboard_input().accepts(input_generation) || !pending_entry_
        || pending_input_generation_ != input_generation) {
        cancel_pending_paste();
        return false;
    }
    if (!written) {
        if (!original_clipboard_) {
            IDataObject* original = nullptr;
            const HRESULT original_result = OleGetClipboard(&original);
            if (!keyboard_input().accepts(input_generation) || !pending_entry_) {
                if (original) original->Release();
                cancel_pending_paste();
                return false;
            }
            if (FAILED(original_result) || !original) {
                if (GetTickCount64() - pending_started_ >= kRetryTimeoutMs) {
                    fail_pending_paste(L"capture_original", static_cast<DWORD>(original_result));
                    return false;
                }
                if (!SetTimer(window_, kRetryTimer, kRetryIntervalMs, nullptr))
                    fail_pending_paste(L"retry_timer", GetLastError());
                return false;
            }
            original_clipboard_.Attach(original);
            original_clipboard_was_owned_ = owns_current_clipboard();
            const DWORD original_sequence = GetClipboardSequenceNumber();
            original_clipboard_was_complete_ = original_sequence != 0
                && original_sequence == last_complete_capture_sequence_;
        }
        auto data = create_clipboard_data_object(entry, mode, plain_text);
        if (!keyboard_input().accepts(input_generation)) { cancel_pending_paste(); return false; }
        const HRESULT result = data ? OleSetClipboard(data.Get()) : E_OUTOFMEMORY;
        if (data && SUCCEEDED(result)) {
            owned_clipboard_ = std::move(data);
            clipboard_replaced_ = true;
            written = true;
        }
        else SMK_DIAGNOSTIC_EVENT("clipboard.paste_retry", std::format(L"elapsed={} hr=0x{:08X}",
            GetTickCount64() - pending_started_, static_cast<unsigned>(result)));
    }
    if (!keyboard_input().accepts(input_generation)) { cancel_pending_paste(); return false; }
    if (written) {
        pending_clipboard_sequence_ = GetClipboardSequenceNumber();
        suppress_capture_until_ = GetTickCount64() + 300;
        pending_entry_.reset(); pending_plain_text_.clear(); KillTimer(window_, kRetryTimer);
        if (!SetTimer(window_, kSendPasteTimer, kRetryIntervalMs, nullptr)) {
            fail_pending_paste(L"send_timer", GetLastError());
            return false;
        }
        return true;
    }
    if (GetTickCount64() - pending_started_ >= kRetryTimeoutMs) {
        fail_pending_paste(L"clipboard_timeout");
        return false;
    }
    if (!SetTimer(window_, kRetryTimer, kRetryIntervalMs, nullptr))
        fail_pending_paste(L"retry_timer", GetLastError());
    return false;
}

void ClipboardService::restore_original_clipboard() noexcept {
    const bool replaced = std::exchange(clipboard_replaced_, false);
    const bool original_owned = std::exchange(original_clipboard_was_owned_, false);
    const bool original_complete = std::exchange(original_clipboard_was_complete_, false);
    auto original = std::move(original_clipboard_);
    if (replaced && original && owned_clipboard_ && OleIsCurrentClipboard(owned_clipboard_.Get()) == S_OK) {
        const HRESULT result = OleSetClipboard(original.Get());
        if (SUCCEEDED(result)) {
            if (original_owned) owned_clipboard_ = original;
            if (original_owned || original_complete) last_complete_capture_sequence_ = GetClipboardSequenceNumber();
        }
        SMK_DIAGNOSTIC_EVENT("clipboard.paste_restore", std::format(
            L"result=0x{:08X}", static_cast<unsigned>(result)));
    }
}

void ClipboardService::cancel_pending_paste() {
    if (pending_entry_ || paste_target_ || clipboard_replaced_)
        fail_pending_paste(L"input_cancelled", ERROR_CANCELLED);
}

void ClipboardService::fail_pending_paste(std::wstring_view stage, DWORD error) noexcept {
    if (window_) {
        KillTimer(window_, kRetryTimer);
        KillTimer(window_, kSendPasteTimer);
    }
    pending_entry_.reset();
    pending_plain_text_.clear();
    pending_clipboard_sequence_ = 0;
    paste_target_ = nullptr;
    restore_original_clipboard();
    (void)stage;
    (void)error;
    SMK_DIAGNOSTIC_EVENT("clipboard.paste_failed", std::format(
        L"stage={} error={}", stage, error));
}

} // namespace smk::windows
