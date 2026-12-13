#include "ui/SettingsWindow.h"
#include "platform/windows/ShortcutIconResolver.h"

#include <commctrl.h>
#include <ole2.h>
#include <UIAutomation.h>
#include <windowsx.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {
using smk::core::AppSettings;
using smk::updater::UpdateState;
using smk::updater::UpdateViewState;
int failures{}; // 失败断言数。
void expect(bool ok, const char* message) {
    if (!ok) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}

void pump() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

// 只记录设置页发起的命令，完全离线。下载进度由测试按确定顺序送入。
struct Updates final : smk::updater::UpdateController {
    Observer observer; // 窗口观察者。
    UpdateViewState snapshot{UpdateState::idle}; // 当前模拟状态。
    int closes{}, downloads{}, resumes{}, installs{}, preferences{}; // 关闭、下载、续传、安装及默认偏好设置次数。
    bool accelerated{true}; // 最近一次新下载的实际参数。

    void set_observer(Observer value) override { observer = std::move(value); }
    UpdateViewState state() const override { return snapshot; }
    void check() override {}
    void start_download(bool enabled) override { ++downloads; accelerated = enabled; }
    void download_or_resume() override { ++resumes; }
    void pause() override {}
    void continue_in_background() override { snapshot.background = true; }
    void cancel() override {}
    void set_acceleration(bool) override { ++preferences; }
    void next_node() override {}
    bool install() override { ++installs; return true; }
    void settings_closed() override { ++closes; }

    void emit(UpdateState value) {
        ++snapshot.revision;
        snapshot.state = value;
        observer(snapshot);
    }
};

LONG top_in(HWND page, HWND control) {
    RECT bounds{};
    GetWindowRect(control, &bounds);
    MapWindowPoints(nullptr, page, reinterpret_cast<POINT*>(&bounds), 2);
    return bounds.top;
}

// 普通滚轮分帧提交，等待动画结束后再检查末端位置。
void settle_scroll() {
    const auto until = GetTickCount64()+160;
    do {
        pump();
        MsgWaitForMultipleObjectsEx(0,nullptr,10,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
    } while (GetTickCount64()<until);
    pump();
}
// 列表项交替高亮时走实际的父窗口自绘通知，不依赖系统弹出动画的开关。
void check_dropdown_rows(HWND root, HWND combo) {
    const auto source = GetDC(combo);
    const auto dc = CreateCompatibleDC(source);
    const auto image = CreateCompatibleBitmap(source,200,42);
    const auto previous = SelectObject(dc,image);
    DRAWITEMSTRUCT row{};
    row.CtlType = ODT_COMBOBOX;
    row.hwndItem = combo;
    row.hDC = dc;
    row.rcItem = RECT{0,0,200,42};
    row.itemAction = ODA_DRAWENTIRE;
    const auto draw = [&](unsigned i) {
        row.itemID = (i / 2) % 2;
        row.itemState = (i % 2) ? ODS_SELECTED : 0;
        SendMessageW(root,WM_DRAWITEM,GetDlgCtrlID(combo),reinterpret_cast<LPARAM>(&row));
    };
    COLORREF samples[4]{};
    for (unsigned i=0; i<4; ++i) {
        draw(i);
        samples[i] = GetPixel(dc,15,12);
    }
    expect(samples[0] != CLR_INVALID && samples[0] != samples[1] && samples[2] != samples[3],
        "下拉列表两行高亮和普通状态不同");
    const auto before = GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i=0; i<1000; ++i) draw(i);
    GdiFlush();
    std::cout << "下拉选项重复绘制一千次毫秒=" << std::chrono::duration<double,std::milli>(
        std::chrono::steady_clock::now()-start).count() << std::endl;
    expect(GetPixel(dc,15,12)==samples[3] && GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS)<=before+1,
        "反复高亮后选项与图形句柄稳定");
    SelectObject(dc,previous);
    DeleteObject(image);
    DeleteDC(dc);
    ReleaseDC(combo,source);
}

void roll(HWND target, int amount) {
    POINT point{12, 12};
    ClientToScreen(target, &point);
    SendMessageW(target, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(amount)), MAKELPARAM(point.x, point.y));
    if (amount % WHEEL_DELTA == 0) settle_scroll();
    else pump();
}

void click(HWND control) {
    SendMessageW(control, BM_CLICK, 0, 0);
    pump();
}

// --uia（跨线程界面自动化验收）用真实系统客户端访问隔离桌面中的测试窗口。
// 自动化服务并非每台构建设备都可用，因此作为专项入口单独执行。
bool exercise_accessibility(HWND layer, HDESK desktop) {
    using Microsoft::WRL::ComPtr;
    if (!SetThreadDesktop(desktop) || FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return false;
    struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
    ComPtr<IUIAutomation> client;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(client.GetAddressOf())))) return false;
    auto pattern = [&](int id, CONTROLTYPEID type, PATTERNID kind, const wchar_t* name, auto& out) {
        ComPtr<IUIAutomationElement> element;
        CONTROLTYPEID actual{};
        BSTR text{};
        if (FAILED(client->ElementFromHandle(GetDlgItem(layer, id), element.GetAddressOf())) || !element ||
            FAILED(element->get_CurrentControlType(&actual)) || type != actual ||
            FAILED(element->get_CurrentName(&text))) return false;
        const bool matched = text && std::wstring_view(text, SysStringLen(text)) == name;
        SysFreeString(text);
        return matched && SUCCEEDED(element->GetCurrentPatternAs(kind, IID_PPV_ARGS(out.GetAddressOf()))) && out;
    };
    ComPtr<IUIAutomationRangeValuePattern> range;
    ComPtr<IUIAutomationTogglePattern> toggle;
    ComPtr<IUIAutomationSelectionItemPattern> radio;
    double radius{};
    ToggleState state{};
    BOOL selected{};
    return pattern(2013, UIA_SliderControlTypeId, UIA_RangeValuePatternId, L"轮盘大小", range)
        && SUCCEEDED(range->SetValue(191)) && SUCCEEDED(range->get_CurrentValue(&radius)) && radius == 191
        && pattern(2016, UIA_CheckBoxControlTypeId, UIA_TogglePatternId, L"快捷复制", toggle)
        && SUCCEEDED(toggle->Toggle()) && SUCCEEDED(toggle->get_CurrentToggleState(&state)) && state == ToggleState_Off
        && pattern(2011, UIA_RadioButtonControlTypeId, UIA_SelectionItemPatternId, L"8 扇区", radio)
        && SUCCEEDED(radio->Select()) && SUCCEEDED(radio->get_CurrentIsSelected(&selected)) && selected;
}

void run_interactions(bool automation) {
    Updates updates;
    bool accept = true; // 保存到内存或模拟写入失败。
    std::optional<AppSettings> saved;
    smk::ui::SettingsWindow settings;
    if (!settings.create(GetModuleHandleW(nullptr), [&](const AppSettings& value) {
        if (accept) saved = value;
        return accept ? std::optional(value) : std::nullopt;
    }, &updates, L"设置交互测试")) {
        expect(false, "创建隔离设置窗口");
        return;
    }
    AppSettings model;
    auto& first = model.wheel.extended_wheel.slots[0];
    first.name = L"原名称";
    first.mode = L"hotkey";
    first.hotkey = L"F12";
    first.enabled = false;
    model.wheel.radius = 300;
    model.wheel.inner_dead_zone_radius = 200;
    model.wheel.opacity = .29;
    settings.show(model);
    pump();
    const HWND root = FindWindowW(L"SuperMiddleKeyNativeSettings", nullptr);
    if (!root || !IsWindowVisible(root)) {
        expect(false, "设置窗口在测试桌面可见");
        return;
    }
    const auto px = [dpi = GetDpiForWindow(root)](double logical) {
        return static_cast<int>(std::lround(logical * dpi / 96.0));
    };
    const HWND basic = GetDlgItem(root, 3000), wheel = GetDlgItem(root, 3001), about = GetDlgItem(root, 3002);
    auto control = [&](int id) {
        const HWND parent = id >= 2040 ? GetDlgItem(about, 3102)
            : id >= 2030 ? GetDlgItem(wheel, 3101) : GetDlgItem(basic, 3100);
        const HWND result = GetDlgItem(parent, id);
        expect(result != nullptr, "输入层控件可定位");
        return result;
    };
    const HWND radius = control(2013), dead = control(2014), opacity = control(2015);
    const HWND preview = control(2032), mode = control(2033), name = control(2034);
    const auto pos = [](HWND handle) { return SendMessageW(handle, TBM_GETPOS, 0, 0); };
    auto tab = [&](int index) { click(GetDlgItem(root, 2060 + index)); };
    auto reopen = [&](int index) {
        settings.show(model);
        SetWindowPos(root, nullptr, 0, 0, px(960), px(720), SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
        tab(index);
    };
    auto save = [&] { click(GetDlgItem(root, 2001)); };
    auto close = [&] { click(GetDlgItem(root, 2002)); };
    if (automation) {
        std::atomic_bool finished{};
        bool passed = false;
        std::thread worker([&, layer = GetDlgItem(basic, 3100), desktop = GetThreadDesktop(GetCurrentThreadId())] {
            passed = exercise_accessibility(layer, desktop);
            finished = true;
        });
        const auto deadline = GetTickCount64() + 15000;
        while (!finished) {
            if (GetTickCount64() >= deadline) {
                std::cerr << "FAIL: 跨线程界面自动化测试超时\n";
                std::quick_exit(EXIT_FAILURE);
            }
            pump();
            Sleep(1);
        }
        worker.join();
        save();
        expect(passed && saved && saved->wheel.radius == 191 && saved->wheel.sector_count == 8 &&
            !saved->wheel.quick_copy, "辅助功能暴露正确的名称、类型和控件操作，保存结果与操作一致");
        return;
    }
    expect(pos(dead) == 200 && pos(opacity) == 29, "大死区及透明度载入不被截断");
    save();
    if (!saved) { expect(false, "保存设置到内存"); return; }
    expect(saved->wheel.opacity == model.wheel.opacity && saved->wheel.inner_dead_zone_radius == 200 &&
        !saved->wheel.extended_wheel.slots[0].enabled, "保存未修改设置不损失精度或重启禁用绑定");
    for (int percent : {57, 58}) {
        model.wheel.opacity = percent / 100.0;
        reopen(0);
        expect(pos(opacity) == percent, "小数透明度正确取整");
        save();
        expect(saved->wheel.opacity == model.wheel.opacity, "透明度原值无损往返");
    }
    reopen(0);
    SendMessageW(radius,TBM_SETPOS,FALSE,176);
    SendMessageW(dead,TBM_SETPOS,FALSE,30);
    SendMessageW(opacity,TBM_SETPOS,FALSE,88);
    click(control(2011));
    auto actual = model.wheel;
    const auto live = settings.wheel_preview();
    if (live) live->apply_to(actual);
    expect(live && actual.radius == 176 && actual.inner_dead_zone_radius == 30 && actual.opacity == .88 &&
        actual.sector_count == model.wheel.sector_count && saved->wheel.radius == model.wheel.radius,
        "仅三个外观值临时预览，其他草稿和已保存配置不变");
    tab(1);
    expect(settings.wheel_preview() && settings.wheel_preview()->radius == 176,"切页后保留外观预览");
    close();
    expect(!settings.wheel_preview(),"关闭立即撤销外观预览");
    reopen(0);
    expect(settings.wheel_preview() && settings.wheel_preview()->radius == model.wheel.radius,"重开恢复已保存值");
    const auto initial = top_in(basic, radius);
    SetFocus(radius);
    roll(radius, -120);
    expect(pos(radius) == 300 && top_in(basic, radius) == initial - px(48),
        "聚焦滑块接收滚轮只滚动页面");
    for (int i = 0; i < 4; ++i) roll(radius, 30);
    expect(top_in(basic, radius) == initial, "高精度滚轮小幅输入累计后回到原位");
    SendMessageW(radius, TBM_SETPOS, TRUE, 80);
    expect(pos(dead) == 60 && SendMessageW(dead, TBM_GETRANGEMAX, 0, 0) == 60, "缩小半径同步压缩死区");
    SendMessageW(radius, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(px(6), px(13)));
    SendMessageW(radius, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(px(90), px(13)));
    const auto preview_held = settings.wheel_preview();
    expect(preview_held && preview_held->radius == pos(radius) && preview_held->inner_dead_zone_radius == 60,
        "按住滑块时中键可读取最新半径及约束后的死区");
    SendMessageW(radius, WM_LBUTTONUP, 0, MAKELPARAM(px(90), px(13)));
    expect(pos(radius) > 80 && GetCapture() != radius, "可从自绘圆点左侧拖动并释放");
    SendMessageW(radius, TBM_SETPOS, TRUE, 250);
    click(control(2011));
    roll(basic, -360);
    const auto before = top_in(basic, radius);
    RECT viewport{};
    GetClientRect(basic, &viewport);
    const int x = viewport.right - px(6);
    const int y = static_cast<int>(std::lround((initial - before) * viewport.bottom / (824.0 * GetDpiForWindow(root) / 96))) + px(5);
    SendMessageW(basic, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
    expect(GetCapture() == basic && std::abs(top_in(basic, radius) - before) <= 1, "主滚动条按住时保持抓取点");
    SendMessageW(basic, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x, y + px(32)));
    SendMessageW(basic, WM_LBUTTONUP, 0, MAKELPARAM(x, y + px(32)));
    const auto dragged = top_in(basic, radius);
    expect(dragged < before && GetCapture() != basic, "主滚动条连续拖动生效");

    tab(1);
    const auto pick = [&](double degrees) {
        const auto radians = degrees * 3.14159265358979323846 / 180.;
        SendMessageW(preview, WM_LBUTTONDOWN, MK_LBUTTON,
            MAKELPARAM(px(180 + 140 * std::cos(radians)), px(180 + 140 * std::sin(radians))));
        pump();
    };
    pick(-44.5);
    expect(GetWindowTextLengthW(name) == static_cast<int>(first.name.size()),
        "点击预览扇区间隙保持原选择");
    pick(-30);
    expect(!GetWindowTextLengthW(name), "点击可见外圈扇区选择对应槽位");
    pick(-120);
    expect(GetWindowTextLengthW(name) == static_cast<int>(first.name.size()), "重新选中最初的槽位");
    const auto preview_top = top_in(wheel, preview);
    roll(preview, -120);
    expect(top_in(wheel, preview) == preview_top - px(48), "预览区域完整转发滚轮增量");
    roll(mode, -120);
    expect(SendMessageW(mode, CB_GETCURSEL, 0, 0) == 0 && top_in(wheel, preview) == preview_top - px(96),
        "收起的下拉框滚轮不改变绑定模式");
    roll(wheel, -1200);
    check_dropdown_rows(root,mode);
    check_dropdown_rows(root,control(2036));
    SetFocus(mode);
    SendMessageW(mode, CB_SHOWDROPDOWN, TRUE, 0);
    expect(SendMessageW(mode, CB_GETDROPPEDSTATE, 0, 0) != 0, "下拉列表在对应控件处展开");
    roll(wheel, 120);
    expect(!SendMessageW(mode, CB_GETDROPPEDSTATE, 0, 0), "页面移动前自动收起下拉列表");
    roll(wheel, -120);
    SetFocus(mode);
    SendMessageW(mode, WM_KEYDOWN, VK_TAB, 1);
    expect(GetFocus() != mode, "键盘切换焦点可以离开收起的下拉框");
    SetFocus(name);
    const std::wstring long_name(2300, L'文');
    SetWindowTextW(name, long_name.c_str());
    roll(wheel, 1200);
    expect(GetFocus() != name, "编辑框离开可见区后转移焦点");
    settings.show(model);
    pump();
    expect(pos(radius) == 250 && Button_GetCheck(control(2011)) == BST_CHECKED &&
        GetWindowTextLengthW(name) == static_cast<int>(long_name.size()), "再次激活设置保留草稿");
    tab(0);
    expect(top_in(basic, radius) == dragged, "标签切换保留页面位置");
    save();
    expect(saved->wheel.radius == 250 && saved->wheel.sector_count == 8 && saved->wheel.inner_dead_zone_radius == 60 &&
        saved->wheel.extended_wheel.slots[0].name == long_name && !saved->wheel.extended_wheel.slots[0].enabled,
        "保存保留长名称及未改动的禁用状态");
    reopen(0);
    expect(top_in(basic, radius) == initial, "同尺寸关闭重开同步恢复输入层位置");
    close();

    first.mode = L"shortcut";
    first.shortcut_path = (std::filesystem::temp_directory_path() / L"smk-unused-browser.lnk").wstring();
    first.browser_launch_url = L"https://example.invalid/" + std::wstring(2200, L'x');
    reopen(1);
    save();
    expect(saved->wheel.extended_wheel.slots[0].browser_launch_url == first.browser_launch_url, "长网址完整保存");
    reopen(1);
    click(control(2035));
    save();
    expect(saved->wheel.extended_wheel.slots[0].shortcut_path.empty() &&
        saved->wheel.extended_wheel.slots[0].browser_launch_url.empty(), "清空绑定后隐藏输入框不会写回旧网址");

    updates.snapshot.version = L"2.3.0";
    updates.snapshot.release_notes = std::wstring(3200, L'字');
    updates.emit(UpdateState::available);
    pump();
    reopen(2);
    click(control(2047));
    click(control(2042));
    expect(updates.downloads == 1 && !updates.accelerated && !updates.preferences,
        "新下载使用草稿值，不改变已保存的默认偏好");
    updates.snapshot.total = 500;
    updates.emit(UpdateState::downloading);
    pump();
    const auto layout = smk::ui::make_about_page_layout(928, 536, smk::ui::AboutUpdatePresentation::transfer);
    const int track_x = px(layout.release_notes_scroll_track.x + 2);
    const int track_y = px(layout.release_notes_scroll_track.y + 8);
    SendMessageW(about, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(track_x, track_y));
    expect(GetCapture() == about, "日志滚动条捕获鼠标");
    for (int i = 1; i <= 300; ++i) {
        updates.snapshot.received = i;
        updates.emit(UpdateState::downloading);
    }
    pump();
    expect(GetCapture() == about && Button_GetCheck(control(2047)) == BST_UNCHECKED,
        "高频更新保留日志拖动及加速草稿");
    SendMessageW(about, WM_LBUTTONUP, 0, MAKELPARAM(track_x, track_y));
    updates.emit(UpdateState::paused);
    pump();
    click(control(2043));
    expect(updates.resumes == 1 && updates.downloads == 1, "继续下载使用原任务");
    updates.emit(UpdateState::downloading);
    pump();
    const auto prior = updates.closes;
    save();
    expect(!IsWindowVisible(root) && updates.closes == prior + 1 && !saved->update.use_acceleration_nodes,
        "保存成功同步关闭窗口并持久化加速选择");
    reopen(2);
    accept = false;
    save();
    expect(IsWindowVisible(root) && updates.closes == prior + 1, "保存失败不触发关闭通知");
    updates.snapshot.failure_stage = smk::updater::UpdateFailureStage::install;
    updates.emit(UpdateState::failed);
    pump();
    click(control(2042));
    expect(updates.installs == 1 && updates.downloads == 1, "安装失败直接重试安装");
    close();
    expect(updates.closes == prior + 2, "关闭按钮恰好通知一次");
}
}

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto original = GetThreadDesktop(GetCurrentThreadId());
    const auto name = L"SmkSettingsTests-" + std::to_wstring(GetCurrentProcessId());
    const auto desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop || !SetThreadDesktop(desktop)) {
        if (desktop) CloseDesktop(desktop);
        std::cerr << "FAIL: 设置交互测试桌面不可用\n";
        return EXIT_FAILURE;
    }
    if (SUCCEEDED(OleInitialize(nullptr))) {
        run_interactions(argc == 2 && std::string_view(argv[1]) == "--uia");
        expect(smk::windows::shutdown_shortcut_icons(3000), "后台图标任务及时退出");
        OleUninitialize();
    } else expect(false, "初始化测试桌面剪贴板组件");
    SetThreadDesktop(original);
    CloseDesktop(desktop);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
