#include "platform/windows/ClipboardService.h"

#include <atomic>
#include <cstdlib>
#include <psapi.h>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <utility>

namespace {
int failures = 0; // 失败断言数量。
void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}

class MemoryImage final : public IDataObject {
public:
    explicit MemoryImage(std::vector<std::uint8_t> png) : png_(std::move(png)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (id != IID_IUnknown && id != IID_IDataObject) return E_NOINTERFACE;
        *output = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { const auto count = --references_; if (!count) delete this; return count; }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
        if (!format || !medium) return E_POINTER;
        *medium = {};
        if (format->cfFormat == CF_UNICODETEXT && text_enabled) {
            constexpr wchar_t text[] = L"图片来源的文字回退";
            return copy_bytes(text, sizeof(text), medium);
        }
        if (format->cfFormat != RegisterClipboardFormatW(L"PNG")) return DV_E_FORMATETC;
        ++image_requests;
        if (on_image_read) { const auto callback = std::exchange(on_image_read, {}); callback(); }
        if (always_busy || busy_reads-- > 0) return RPC_E_SERVERCALL_RETRYLATER;
        return copy_bytes(png_.data(), png_.size(), medium);
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
        return format && (format->cfFormat == RegisterClipboardFormatW(L"PNG")
            || (text_enabled && format->cfFormat == CF_UNICODETEXT)) ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* output) override {
        if (output) output->ptd = nullptr; return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

    int busy_reads = 0; // 前若干次图片读取暂忙。
    unsigned image_requests = 0; // 实际图片格式读取次数。
    bool always_busy = false; // 模拟持续暂忙，验证有限重试。
    bool text_enabled = false; // 模拟浏览器图片附带的文字表示。
    std::function<void()> on_image_read; // 模拟取数期间泵消息导致的会话或复制变化。
private:
    static HRESULT copy_bytes(const void* bytes, std::size_t size, STGMEDIUM* medium) {
        const auto global = GlobalAlloc(GMEM_MOVEABLE, size);
        if (!global) return E_OUTOFMEMORY;
        auto* memory = GlobalLock(global);
        if (!memory) { GlobalFree(global); return E_OUTOFMEMORY; }
        std::memcpy(memory, bytes, size); GlobalUnlock(global);
        medium->tymed = TYMED_HGLOBAL; medium->hGlobal = global; return S_OK;
    }
    std::atomic<ULONG> references_{1}; // 接口引用计数。
    std::vector<std::uint8_t> png_; // 独立内存图片字节。
};

void pump_for(DWORD duration_ms) {
    const auto until = GetTickCount64() + duration_ms;
    do {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        Sleep(5);
    } while (GetTickCount64() < until);
}

HWND capture_window() {
    HWND window = nullptr;
    while ((window = FindWindowExW(HWND_MESSAGE, window, L"SuperMiddleKeyNativeClipboardListener", nullptr))) {
        DWORD process = 0;
        if (GetWindowThreadProcessId(window, &process) == GetCurrentThreadId() && process == GetCurrentProcessId()) return window;
    }
    return nullptr;
}

struct Fixture {
    smk::core::ClipboardHistory history{8}; // 本次测试独立历史。
    Microsoft::WRL::ComPtr<MemoryImage> image; // 当前内存图片来源。
    DWORD sequence = 101; // 独立序列号，不读取或更改真实剪贴板内容。
    unsigned object_reads = 0; // 剪贴板对象读取次数。
    unsigned changes = 0; // 实际历史变动次数。
    unsigned open_failures = 0; // 前若干次取得对象暂忙。
    std::unique_ptr<smk::windows::ClipboardService> service; // 使用真实消息窗口及定时器的生产服务。
    explicit Fixture(const std::vector<std::uint8_t>& png, bool images_enabled = true) {
        image.Attach(new MemoryImage(png));
        smk::windows::ClipboardCaptureSource source;
        source.read = [this](IDataObject** output) {
            ++object_reads; *output = nullptr;
            if (open_failures) { --open_failures; return CLIPBRD_E_CANT_OPEN; }
            *output = image.Get(); image->AddRef(); return S_OK;
        };
        source.sequence = [this] { return sequence; };
        source.contains_image = [] { return true; };
        service = std::make_unique<smk::windows::ClipboardService>(history, [this] { ++changes; }, images_enabled,
            std::move(source));
        expect(service->start(GetModuleHandleW(nullptr)), "memory capture listener starts");
        const auto window = capture_window();
        expect(window && RemoveClipboardFormatListener(window), "isolate memory tests from desktop clipboard updates");
        MSG pending{};
        while (window && PeekMessageW(&pending, window, WM_CLIPBOARDUPDATE, WM_CLIPBOARDUPDATE, PM_REMOVE)) {}
    }
};

// 后台线程内创建独立数据对象，主线程不持有也不访问后台单元的接口。
struct DelayedSource {
    std::atomic_uint reads{0}; // 实际开始的读取次数。
    std::atomic<DWORD> thread_id{0}; // 读取所在线程。
    std::atomic_bool blocked{true}; // 可控来源挂起，验证界面不等待同步取数。
    std::atomic_uint failures_left{0}; // 本次测试中需要重试的次数。
    std::atomic_bool exited{false}; // 测试结束前确认阻塞已解除。
    std::vector<std::uint8_t> png; // 供每次读取时独立创建数据对象的样本。
};

template<class Predicate>
bool pump_until(Predicate ready, DWORD timeout_ms = 2000) {
    const auto until = GetTickCount64() + timeout_ms;
    while (!ready() && GetTickCount64() < until) pump_for(10);
    return ready();
}

void background_capture(const std::vector<std::uint8_t>& png) {
    auto delay = std::make_shared<DelayedSource>();
    delay->png = png;
    smk::core::ClipboardHistory history(8);
    std::atomic<DWORD> sequence{105};
    smk::windows::ClipboardCaptureSource source;
    source.read = [delay](IDataObject** result) {
        delay->thread_id = GetCurrentThreadId();
        ++delay->reads;
        if (delay->failures_left > 0) {
            --delay->failures_left;
            *result = nullptr;
            return CLIPBRD_E_CANT_OPEN;
        }
        const auto until = GetTickCount64() + 2000;
        while (delay->blocked && GetTickCount64() < until) Sleep(5);
        *result = new MemoryImage(delay->png);
        delay->exited = true;
        return S_OK;
    };
    source.sequence = [&] { return sequence.load(); };
    source.contains_image = [] { return true; };
    source.background_read = true;
    unsigned commits = 0;
    smk::windows::ClipboardService service(history, [&] { ++commits; }, true, std::move(source));
    if (!service.start(GetModuleHandleW(nullptr))) {
        expect(false, "后台取数线程启动");
        return;
    }
    HWND listener = capture_window();
    expect(listener && RemoveClipboardFormatListener(listener), "取数测试隔离系统剪贴板");
    MSG pending{};
    while (listener && PeekMessageW(&pending, listener, WM_CLIPBOARDUPDATE, WM_CLIPBOARDUPDATE, PM_REMOVE)) {}
    expect(service.capture_current() && pump_until([&] { return delay->reads.load() == 1; })
        && delay->thread_id != GetCurrentThreadId() && !delay->exited, "界面无需等待独立单元中的阻塞来源");
    for (int i = 0; i < 40; ++i) {
        ++sequence;
        expect(service.capture_current(), "接受后续更新请求");
    }
    delay->blocked = false;
    expect(pump_until([&] { return commits == 1; }) && history.entries().size() == 1
        && history.entries().front().source_clipboard_sequence == sequence && delay->reads == 2,
        "连续更新仅取最新待处理请求，迟到结果不会混入历史");
    delay->blocked = true;
    ++sequence;
    (void)service.capture_current();
    expect(pump_until([&] { return delay->reads == 3; }), "获取清空前请求");
    history.clear();
    delay->blocked = false;
    pump_for(180);
    expect(history.entries().empty() && commits == 1, "清空历史屏蔽迟到的捕获结果");
    delay->failures_left = 2;
    ++sequence;
    const auto retry_start = GetTickCount64();
    (void)service.capture_current();
    expect(pump_until([&] { return commits == 2; }) && delay->reads == 6
        && history.entries().size() == 1 && history.entries().front().source_clipboard_sequence == sequence,
        "后台对象两次暂忙后仅提交一次最新历史");
    std::cout << "async_retry_elapsed_ms=" << GetTickCount64() - retry_start << '\n';
    history.clear();
    delay->blocked = true;
    ++sequence;
    (void)service.capture_current();
    expect(pump_until([&] { return delay->reads == 7; }), "获取退出前请求");
    delay->exited = false;
    service.stop(10);
    expect(!delay->exited, "停止时不无限等待外部取数");
    delay->blocked = false;
    expect(pump_until([&] { return delay->exited.load(); }) && history.entries().empty() && commits == 2,
        "超时后工作线程不会访问已解除绑定的窗口");
}

// 通过环境变量显式启用。准备样本的时间与生产取数分开统计，测试不修改桌面剪贴板。
void stress_capture() {
    constexpr UINT edge = 3072;
    constexpr unsigned iterations = 8;
    const auto begin = GetTickCount64();
    auto samples = std::make_shared<std::vector<std::vector<std::uint8_t>>>();
    for (unsigned i = 0; i < iterations; ++i) {
        std::vector<std::uint8_t> pixels(edge * edge * 4, 255);
        for (UINT y = 0; y < edge; ++y) {
            for (UINT x = 0; x < edge; ++x) {
                auto* pixel = pixels.data() + (edge * y + x) * 4;
                pixel[0] = static_cast<std::uint8_t>(x + i);
                pixel[1] = static_cast<std::uint8_t>(y);
                pixel[2] = static_cast<std::uint8_t>(x + y);
            }
        }
        auto image = smk::windows::normalize_bgra_payload(edge, edge, pixels);
        if (!image) { expect(false, "生成大图测试样本"); return; }
        samples->push_back(std::move(image->png));
    }
    std::cout << "capture_fixture_ms=" << GetTickCount64() - begin << '\n';
    auto reads = std::make_shared<std::atomic_uint>(0);
    unsigned commits = 0;
    DWORD sequence = 200;
    smk::core::ClipboardHistory history(8);
    smk::windows::ClipboardCaptureSource source;
    source.read = [reads, samples](IDataObject** output) {
        *output = new MemoryImage(samples->at((*reads)++));
        return S_OK;
    };
    source.sequence = [&] { return sequence; };
    source.contains_image = [] { return true; };
    source.background_read = true;
    smk::windows::ClipboardService service(history, [&] { ++commits; }, true, std::move(source));
    if (!service.start(GetModuleHandleW(nullptr))) { expect(false, "启动大图压力测试服务"); return; }
    const auto listener = capture_window();
    if (!listener || !RemoveClipboardFormatListener(listener)) { expect(false, "隔离桌面通知"); return; }
    MSG pending{};
    while (PeekMessageW(&pending, listener, WM_CLIPBOARDUPDATE, WM_CLIPBOARDUPDATE, PM_REMOVE)) {}
    const auto started = GetTickCount64();
    ULONGLONG max_gap = 0, prev = started;
    SIZE_T max_private = 0, max_working = 0;
    for (unsigned i = 0; i < iterations; ++i) {
        ++sequence;
        const auto sent = GetTickCount64();
        const auto queued = service.capture_current();
        const auto cost = GetTickCount64() - sent;
        while (commits == i && GetTickCount64() - sent < 30000) {
            pump_for(5);
            const auto now = GetTickCount64();
            max_gap = std::max(max_gap, now - prev);
            prev = now;
            PROCESS_MEMORY_COUNTERS_EX mem{};
            if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem))) {
                max_private = std::max(max_private, mem.PrivateUsage);
                max_working = std::max(max_working, mem.WorkingSetSize);
            }
        }
        std::cout << "capture_trial=" << i + 1 << " submit_ms=" << cost << " total_ms=" << GetTickCount64() - sent
            << " payload_bytes=" << history.payload_bytes() << '\n';
        if (!queued || commits != i + 1 || history.entries().size() != i + 1
            || history.entries().front().source_clipboard_sequence != sequence) {
            expect(false, "完整大图历史顺序及来源序列保持一致");
            return;
        }
    }
    std::cout << "capture_stress_ms=" << GetTickCount64() - started << " max_pump_gap_ms=" << max_gap
        << " peak_private_bytes=" << max_private << " peak_working_bytes=" << max_working << '\n';
    expect(max_gap < 1000, "图片处理期间消息线程间隔低于输入保护阈值");
}
}

int main() {
    const auto ole = OleInitialize(nullptr);
    if (FAILED(ole)) return 2;
    const auto payload = smk::windows::normalize_bgra_payload(1, 1, {30, 60, 90, 255});
    if (!payload) { OleUninitialize(); return 2; }
    background_capture(payload->png);
    {
        Fixture fixture(payload->png);
        fixture.service->resume_capture();
        fixture.history.clear();
        pump_for(410);
        expect(fixture.history.entries().empty() && fixture.object_reads == 0, "清空历史时作废尚未到期的补读");
    }
    wchar_t stress[2]{};
    if (GetEnvironmentVariableW(L"SMK_CLIPBOARD_STRESS", stress, 2) == 1 && stress[0] == L'1') stress_capture();
    {
        Fixture fixture(payload->png);
        fixture.image->busy_reads = 2;
        fixture.image->text_enabled = true;
        expect(!fixture.service->capture_current() && fixture.history.entries().empty(),
            "temporary image failure retains the capture request without prematurely storing text");
        pump_for(450);
        expect(fixture.history.entries().size() == 1 && fixture.history.entries()[0].has_image()
            && fixture.image->image_requests == 3 && fixture.changes == 1,
            "real capture timers recover the delayed image and add exactly one image entry");
    }
    {
        Fixture fixture(payload->png);
        fixture.open_failures = 1;
        expect(!fixture.service->capture_current(), "clipboard open contention schedules a retry");
        pump_for(180);
        expect(fixture.object_reads == 2 && fixture.history.entries().size() == 1,
            "clipboard object acquisition still recovers through the existing path");
    }
    {
        Fixture fixture(payload->png);
        fixture.image->always_busy = true;
        fixture.image->text_enabled = true;
        (void)fixture.service->capture_current();
        pump_for(2100);
        expect(fixture.image->image_requests == 6 && fixture.history.entries().size() == 1
            && !fixture.history.entries()[0].has_image(),
            "persistent source errors stop after six attempts and preserve the available text fallback");
        const auto requests = fixture.object_reads;
        pump_for(150);
        expect(fixture.object_reads == requests, "exhausted capture retries remain stopped");
        fixture.image->always_busy = false;
        fixture.service->resume_capture();
        pump_for(400);
        expect(!fixture.history.entries().empty() && fixture.history.entries()[0].has_image(),
            "resume can recover an incomplete capture even when its sequence has not changed");
    }
    {
        Fixture fixture(payload->png);
        fixture.image->always_busy = true;
        (void)fixture.service->capture_current();
        fixture.sequence = 102;
        fixture.image->always_busy = false;
        pump_for(180);
        expect(fixture.object_reads == 1 && fixture.history.entries().empty(),
            "an old retry never consumes a different clipboard sequence");
        expect(fixture.service->capture_current() && fixture.history.entries().size() == 1,
            "a new capture request reads the new clipboard independently");
    }
    {
        Fixture fixture(payload->png);
        fixture.image->on_image_read = [&fixture] { fixture.service->suspend_capture(); };
        expect(!fixture.service->capture_current() && fixture.history.entries().empty(),
            "locking during a reentrant source call prevents stale history insertion");
        const auto reads = fixture.object_reads;
        pump_for(180);
        expect(fixture.object_reads == reads, "suspend cancels outstanding image reads");
        fixture.service->resume_capture();
        fixture.service->resume_capture();
        pump_for(420);
        expect(fixture.history.entries().size() == 1 && fixture.object_reads == reads + 1,
            "duplicate wake and unlock events coalesce into one delayed capture");
        fixture.service->resume_capture();
        pump_for(400);
        expect(fixture.object_reads == reads + 1, "resume does not promote already captured clipboard contents");
    }
    {
        Fixture fixture(payload->png);
        fixture.image->always_busy = true;
        (void)fixture.service->capture_current();
        const auto window = capture_window();
        expect(window != nullptr, "find only the test's clipboard window");
        fixture.sequence = 102;
        fixture.image->always_busy = false;
        SendMessageW(window, WM_CLIPBOARDUPDATE, 0, 0);
        SendMessageW(window, WM_TIMER, 4, 0); // 已取消的旧重试消息，不得绕过新复制的静默期。
        SendMessageW(window, WM_TIMER, 5, 0); // 未安排的恢复消息，也不得触发捕获。
        expect(fixture.object_reads == 1, "queued stale timer messages cannot consume a new capture generation");
        pump_for(200);
        expect(fixture.object_reads == 2 && fixture.history.entries().size() == 1,
            "the new clipboard update is captured once after its own stabilization delay");
    }
    {
        Fixture fixture(payload->png);
        fixture.image->on_image_read = [&fixture] { fixture.sequence = 102; };
        expect(!fixture.service->capture_current() && fixture.history.entries().empty(),
            "clipboard changes inside a source call discard the old capture result");
        SendMessageW(capture_window(), WM_TIMER, 4, 0);
        expect(fixture.object_reads == 1, "a changed sequence starts a new quiet period rather than an old retry");
        pump_for(200);
        expect(fixture.object_reads == 2 && fixture.history.entries().size() == 1
            && fixture.history.entries()[0].source_clipboard_sequence == 102,
            "delayed rendering sequence changes recover through a fresh stable capture generation");
    }
    {
        Fixture fixture(payload->png);
        fixture.image->on_image_read = [&fixture] {
            ++fixture.sequence;
            fixture.image->busy_reads = 2;
            SendMessageW(capture_window(), WM_CLIPBOARDUPDATE, 0, 0);
            pump_for(1850); // 模拟旧来源长时间泵消息，新代次没有实际取数时不得耗尽预算。
        };
        expect(!fixture.service->capture_current(), "reentrant clipboard updates invalidate an old in-flight read");
        pump_for(750);
        expect(fixture.history.entries().size() == 1 && fixture.history.entries()[0].has_image(),
            "reentrant timer messages do not exhaust the new generation before it can read");
    }
    {
        Fixture fixture(payload->png);
        fixture.service->suspend_capture();
        fixture.service->suspend_capture(smk::windows::ClipboardCapturePauseReason::disconnected);
        fixture.service->suspend_capture(smk::windows::ClipboardCapturePauseReason::power);
        fixture.service->resume_capture(smk::windows::ClipboardCapturePauseReason::power);
        pump_for(400);
        expect(fixture.object_reads == 0, "automatic power resume cannot clear an ongoing session lock");
        fixture.service->resume_capture(smk::windows::ClipboardCapturePauseReason::disconnected);
        pump_for(400);
        expect(fixture.object_reads == 0, "reconnecting cannot clear an ongoing session lock");
        fixture.service->resume_capture();
        pump_for(400);
        expect(fixture.object_reads == 1 && fixture.history.entries().size() == 1,
            "capture resumes only after both power and session suspension have cleared");
    }
    {
        Fixture fixture(payload->png);
        smk::core::ClipboardEntry entry;
        entry.is_image_content = true;
        entry.image_png_bytes = std::make_shared<const std::vector<std::uint8_t>>(payload->png);
        const bool posted = fixture.service->paste_entry(entry, smk::core::PasteMode::formatted);
        expect(posted, "prepare a cancellable paste against the current foreground window");
        // 在派送粘贴消息前同步取消：只建立抑制窗口，不发送按键或写入真实剪贴板。
        fixture.service->cancel_pending_paste();
        fixture.service->resume_capture();
        ++fixture.sequence;
        SendMessageW(capture_window(), WM_CLIPBOARDUPDATE, 0, 0);
        const auto deadline = GetTickCount64() + 3000;
        while (fixture.history.entries().empty() && GetTickCount64() < deadline) pump_for(10);
        expect(fixture.history.entries().size() == 1 && fixture.history.entries()[0].has_image(),
            "updates inside paste suppression preserve the pending session recovery read");
    }
    {
        Fixture fixture(payload->png, false);
        fixture.image->text_enabled = true;
        fixture.service->suspend_capture(); fixture.service->resume_capture(); pump_for(400);
        expect(fixture.object_reads == 1 && fixture.history.entries().size() == 1
            && !fixture.history.entries()[0].has_image(),
            "resume preserves text capture without enabling the user's disabled image toggle");
        fixture.service->set_capture_images(true); pump_for(400);
        expect(!fixture.history.entries().empty() && fixture.history.entries()[0].has_image(),
            "enabling image capture schedules a controlled recovery read");
    }
    OleUninitialize();
    if (!failures) std::cout << "Clipboard capture recovery tests passed.\n";
    return failures ? 1 : 0;
}
