#include "platform/windows/ElevationService.h"
#include "platform/windows/ExtendedActionExecutor.h"

#include <ole2.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace {
using namespace smk::windows;
namespace fs = std::filesystem;
std::atomic_int failures{0}; // 失败断言计数，兼容工作线程中的断言。
constexpr wchar_t kWindowClass[] = L"SuperMiddleKeyIndependentLaunchTestWindow";

void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}

template <typename Predicate>
bool wait_until(Predicate predicate, DWORD timeout = 5000) {
    const auto deadline = GetTickCount64() + timeout;
    while (GetTickCount64() < deadline) {
        if (predicate()) return true;
        Sleep(20);
    }
    return predicate();
}

struct LaunchProbe { // 线程安全的启动请求记录，不调用真实的管理员授权界面。
    std::mutex mutex; // 保护工作线程写入和测试线程读取。
    std::vector<ExtendedProcessLaunchRequest> requests; // 按实际顺序保存的启动请求。

    void record(const ExtendedProcessLaunchRequest& request) {
        std::scoped_lock lock(mutex);
        requests.push_back(request);
    }
    std::vector<ExtendedProcessLaunchRequest> snapshot() {
        std::scoped_lock lock(mutex);
        return requests;
    }
};

struct Fixture {
    fs::path root; // 本次测试独占的临时目录。
    std::wstring executable; // 测试进程自身的路径。

    Fixture() {
        wchar_t path[32768]{};
        GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        executable = path;
        root = fs::temp_directory_path() / (L"smk-launch-权限 " + std::to_wstring(GetCurrentProcessId())
            + L"-" + std::to_wstring(GetTickCount64()));
        fs::create_directories(root);
    }
    ~Fixture() {
        std::error_code error;
        fs::remove_all(root, error);
    }
    std::wstring shortcut(const wchar_t* name, const std::wstring& target,
        const std::wstring& arguments, const std::wstring& working, bool administrator = false) {
        Microsoft::WRL::ComPtr<IShellLinkW> link;
        Microsoft::WRL::ComPtr<IPersistFile> persist;
        Microsoft::WRL::ComPtr<IShellLinkDataList> data;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))
            || FAILED(link.As(&persist)) || FAILED(link.As(&data))) {
            expect(false, "创建测试快捷方式接口");
            return {};
        }
        expect(SUCCEEDED(link->SetPath(target.c_str())) && SUCCEEDED(link->SetArguments(arguments.c_str()))
            && SUCCEEDED(link->SetWorkingDirectory(working.c_str())), "设置快捷方式的目标、参数和工作目录");
        DWORD flags = 0;
        expect(SUCCEEDED(data->GetFlags(&flags)) && SUCCEEDED(data->SetFlags(
            administrator ? flags | SLDF_RUNAS_USER : flags & ~SLDF_RUNAS_USER)), "设置快捷方式的管理员运行标记");
        const auto path = (root / name).wstring();
        expect(SUCCEEDED(persist->Save(path.c_str(), TRUE)), "保存测试快捷方式");
        return path;
    }
};

smk::core::ExtendedWheelActionSlot action_for(const std::wstring& shortcut) {
    smk::core::ExtendedWheelActionSlot action;
    action.slot_index = 0;
    action.enabled = true;
    action.mode = L"shortcut";
    action.shortcut_path = shortcut;
    action.second_trigger_behavior = L"close";
    return action;
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_CLOSE || message == WM_TIMER) { DestroyWindow(window); return 0; }
    if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, wparam, lparam);
}

int run_window_helper(const wchar_t* title) {
    WNDCLASSW type{};
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpfnWndProc = window_proc;
    type.lpszClassName = kWindowClass;
    RegisterClassW(&type);
    const HWND window = CreateWindowW(kWindowClass, title, WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 320, 200, nullptr, nullptr, type.hInstance, nullptr);
    if (!window) return EXIT_FAILURE;
    ShowWindow(window, SW_SHOWNORMAL);
    SetTimer(window, 1, 15'000, nullptr);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return EXIT_SUCCESS;
}

void fallback_and_independent_window_test(Fixture& fixture, const std::wstring& shortcut) {
    LaunchProbe probe;
    HANDLE observer = nullptr;
    const auto title = fixture.root.filename().wstring();
    ExtendedActionExecutor executor([&](const ExtendedProcessLaunchRequest& request) -> ExtendedProcessLaunchResult {
        probe.record(request);
        if (!request.run_as_administrator) {
            SetLastError(ERROR_ACCESS_DENIED); // 错误来源以返回结果为准，不依赖稍后读取的线程错误码。
            return {nullptr, 0, false, ERROR_ELEVATION_REQUIRED};
        }
        if (observer) return {nullptr, 0, true};
        std::wstring command = L"\"" + fixture.executable + L"\" --launch-test-window \"" + title + L"\"";
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(fixture.executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                nullptr, fixture.root.c_str(), &startup, &child)) return {nullptr, 0, false, GetLastError()};
        CloseHandle(child.hThread);
        expect(DuplicateHandle(GetCurrentProcess(), child.hProcess, GetCurrentProcess(), &observer,
            0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE, "保留独立窗口测试的进程观察句柄");
        return {child.hProcess, child.dwProcessId, true};
    });
    expect(executor.start(), "权限回退测试工作线程启动");
    auto action = action_for(shortcut);
    executor.enqueue(action);
    HWND window = nullptr;
    expect(wait_until([&] { return (window = FindWindowW(kWindowClass, title.c_str())) != nullptr; }),
        "模拟授权成功后启动真实独立窗口");
    Sleep(1300);
    executor.enqueue(action);
    expect(wait_until([&] { return probe.snapshot().size() >= 4; }, 3000),
        "独立启动不建立受控会话，关闭配置下再次触发仍请求启动");
    expect(window && IsWindow(window), "再次触发不会关闭独立窗口");
    Sleep(1300);
    action.second_trigger_behavior = L"minimize";
    executor.enqueue(action);
    expect(wait_until([&] { return probe.snapshot().size() >= 6; }, 3000),
        "最小化配置下再次触发仍请求独立启动");
    expect(executor.shutdown(5000), "独立启动测试工作线程正常退出");
    expect(window && IsWindow(window) && !IsIconic(window), "独立窗口不被第二次触发最小化");
    const auto requests = probe.snapshot();
    expect(requests.size() == 6, "每次触发只尝试一次普通启动和一次管理员启动");
    if (requests.size() >= 2) {
        const auto info = resolve_shortcut(shortcut);
        expect(!requests[0].run_as_administrator && requests[1].run_as_administrator,
            "需要提升权限错误会回退为系统管理员授权请求");
        expect(info && requests[1].executable == info->target_path && requests[1].arguments == info->arguments
            && requests[1].working_directory == info->working_directory,
            "权限回退保留中文、空格、引号参数及原始工作目录");
    }
    if (window && IsWindow(window)) PostMessageW(window, WM_CLOSE, 0, 0);
    if (observer) {
        expect(WaitForSingleObject(observer, 5000) == WAIT_OBJECT_0, "独立测试窗口正常关闭");
        CloseHandle(observer);
    }
}

void cancellation_and_failure_tests(Fixture& fixture, const std::wstring& shortcut) {
    const auto marker = fixture.shortcut(L"队列标记.lnk", fixture.executable, L"--marker", fixture.root.wstring());
    LaunchProbe probe;
    ExtendedActionExecutor executor([&](const ExtendedProcessLaunchRequest& request) -> ExtendedProcessLaunchResult {
        probe.record(request);
        if (request.arguments == L"--marker") return {nullptr, 0, false, ERROR_FILE_NOT_FOUND};
        if (!request.run_as_administrator) return {nullptr, 0, false, ERROR_ELEVATION_REQUIRED};
        if (probe.snapshot().size() == 2) Sleep(1400); // 模拟超过原始冷却期的授权等待。
        return {nullptr, 0, false, ERROR_CANCELLED};
    });
    expect(executor.start(), "取消授权测试工作线程启动");
    const auto action = action_for(shortcut);
    executor.enqueue(action);
    expect(wait_until([&] { return probe.snapshot().size() == 2; }), "授权请求进入模拟等待");
    executor.enqueue(action);
    executor.enqueue(action_for(marker));
    expect(wait_until([&] { return probe.snapshot().size() >= 3; }), "取消授权后后续槽位仍可执行");
    auto requests = probe.snapshot();
    expect(requests.size() == 3 && requests.back().arguments == L"--marker",
        "从取消授权时重新计冷却，积压触发不会立即再次弹出授权");
    Sleep(1300);
    executor.enqueue(action);
    expect(wait_until([&] { return probe.snapshot().size() >= 5; }), "冷却结束后允许用户重新请求授权");
    expect(executor.shutdown(5000), "取消授权后不阻塞工作线程退出");
    expect(probe.snapshot().size() == 5, "取消授权不自动重试也不登记六秒窗口等待会话");

    for (const DWORD error : {ERROR_ACCESS_DENIED, ERROR_FILE_NOT_FOUND, ERROR_BAD_EXE_FORMAT}) {
        LaunchProbe failed;
        ExtendedActionExecutor failing([&](const ExtendedProcessLaunchRequest& request) -> ExtendedProcessLaunchResult {
            failed.record(request);
            return {nullptr, 0, false, error};
        });
        expect(failing.start(), "普通启动错误测试工作线程启动");
        failing.enqueue(action);
        expect(wait_until([&] { return !failed.snapshot().empty(); }), "普通启动错误已执行");
        expect(failing.shutdown(5000), "普通启动失败后工作线程正常退出");
        const auto attempts = failed.snapshot();
        expect(attempts.size() == 1 && !attempts.front().run_as_administrator,
            "访问拒绝、路径丢失及无效程序格式不会被误判为需要提权");
    }
}

void shortcut_flag_and_browser_tests(Fixture& fixture, const std::wstring& shortcut) {
    const auto admin_shortcut = fixture.shortcut(L"管理员.lnk", fixture.executable,
        L"--管理员 \"参数 有空格\"", fixture.root.wstring(), true);
    const auto normal_info = resolve_shortcut(shortcut);
    const auto admin_info = resolve_shortcut(admin_shortcut);
    expect(normal_info && !normal_info->run_as_administrator && admin_info && admin_info->run_as_administrator,
        "快捷方式解析区分普通运行和以管理员身份运行标记");
    LaunchProbe admin_probe;
    ExtendedActionExecutor admin([&](const ExtendedProcessLaunchRequest& request) -> ExtendedProcessLaunchResult {
        admin_probe.record(request);
        return {nullptr, 0, false, ERROR_CANCELLED};
    });
    expect(admin.start(), "管理员快捷方式测试工作线程启动");
    admin.enqueue(action_for(admin_shortcut));
    expect(wait_until([&] { return !admin_probe.snapshot().empty(); }), "管理员快捷方式已请求启动");
    expect(admin.shutdown(5000), "管理员快捷方式取消后工作线程退出");
    const auto admin_requests = admin_probe.snapshot();
    expect(admin_requests.size() == 1 && admin_requests[0].run_as_administrator == !is_administrator(),
        "普通权限尊重快捷方式管理员标记，已提升权限时沿用普通启动路径");

    const auto browser = fixture.root / L"chrome.exe";
    { std::ofstream file(browser); file << "模拟浏览器目标，实际启动由替身处理"; }
    const auto browser_shortcut = fixture.shortcut(L"浏览器.lnk", browser.wstring(),
        L"--profile-directory=\"Profile 2\"", L"");
    LaunchProbe browser_probe;
    ExtendedActionExecutor browser_executor([&](const ExtendedProcessLaunchRequest& request) -> ExtendedProcessLaunchResult {
        browser_probe.record(request);
        return request.run_as_administrator ? ExtendedProcessLaunchResult{nullptr, 0, true}
            : ExtendedProcessLaunchResult{nullptr, 0, false, ERROR_ELEVATION_REQUIRED};
    });
    expect(browser_executor.start(), "浏览器提权测试工作线程启动");
    auto action = action_for(browser_shortcut);
    action.browser_launch_url = L"example.com/权限";
    browser_executor.enqueue(action);
    expect(wait_until([&] { return browser_probe.snapshot().size() >= 2; }), "浏览器进入权限回退");
    expect(browser_executor.shutdown(5000), "浏览器独立启动后工作线程退出");
    const auto requests = browser_probe.snapshot();
    expect(requests.size() == 2 && requests[0].arguments == requests[1].arguments
        && requests[1].arguments.find(L"--profile-directory=\"Profile 2\"") != std::wstring::npos
        && requests[1].arguments.find(L"--new-window") != std::wstring::npos
        && requests[1].arguments.find(L"https://example.com/权限") != std::wstring::npos
        && requests[1].working_directory == fixture.root.wstring(),
        "浏览器提权保留用户配置、独立窗口参数、目标网址及默认工作目录");
}

void emergency_reset_test(const std::wstring& shortcut) {
    LaunchProbe probe;
    ExtendedActionExecutor executor([&](const ExtendedProcessLaunchRequest& request) -> ExtendedProcessLaunchResult {
        probe.record(request);
        keyboard_input().emergency_reset(keyboard_input().generation());
        return {nullptr, 0, false, ERROR_ELEVATION_REQUIRED};
    });
    expect(executor.start(), "急停边界测试工作线程启动");
    executor.enqueue(action_for(shortcut));
    expect(wait_until([&] { return !probe.snapshot().empty(); }), "普通启动过程中模拟急停");
    expect(executor.shutdown(5000), "急停后工作线程退出");
    expect(probe.snapshot().size() == 1 && keyboard_input().paused(), "普通启动失败后发生急停，不再请求管理员授权");
    keyboard_input().resume();
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--launch-test-window") return run_window_helper(argv[2]);
    if (FAILED(OleInitialize(nullptr))) return EXIT_FAILURE;
    {
        Fixture fixture;
        const auto shortcut = fixture.shortcut(L"普通 应用.lnk", fixture.executable,
            L"--参数 \"中文 有空格\" --path=\"C:\\目录\\文件.txt\"", fixture.root.wstring());
        fallback_and_independent_window_test(fixture, shortcut);
        cancellation_and_failure_tests(fixture, shortcut);
        shortcut_flag_and_browser_tests(fixture, shortcut);
        emergency_reset_test(shortcut);
    }
    OleUninitialize();
    return failures.load() ? EXIT_FAILURE : EXIT_SUCCESS;
}
