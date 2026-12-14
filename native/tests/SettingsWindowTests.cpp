#include "ui/SettingsWindow.h"
#include "platform/windows/ExtendedActionExecutor.h"
#include "platform/windows/ManagedShortcutStore.h"
#include "platform/windows/ShortcutDropTarget.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <ole2.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}
void pump() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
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
HWND child_with_id(HWND parent, int id) {
    HWND result = nullptr;
    struct Search { int id; HWND* result; } search{id, &result};
    EnumChildWindows(parent, [](HWND child, LPARAM context) -> BOOL {
        auto& search = *reinterpret_cast<Search*>(context);
        if (GetDlgCtrlID(child) == search.id) { *search.result = child; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return result;
}

struct ShortcutDialogTest {
    HWND owner; // 本用例的设置窗口。
    const std::wstring& path; // 要输入的完整目标路径。
    bool cancel; // 输入路径后是否按取消按钮。
    ULONGLONG deadline = GetTickCount64() + 5'000; // 关闭未响应对话框的时刻。
    UINT_PTR timer = 0; // 对话框运行期间的线程计时器编号。
    bool entered_path = false; // 文件名框已填写目标路径。
    bool clicked = false; // 已向原生按钮投递点击消息。
    bool timed_out = false; // 对话框是否因超过等待时间而关闭。
    static inline thread_local ShortcutDialogTest* active = nullptr; // 当前线程运行的选择框用例。

    static void CALLBACK tick(HWND, UINT, UINT_PTR timer, DWORD) {
        if (!active || active->timer != timer) return;
        auto& request = *active;
        request.timed_out = GetTickCount64() >= request.deadline;
        if (request.clicked && !request.timed_out) return;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM context) -> BOOL {
            auto& request = *reinterpret_cast<ShortcutDialogTest*>(context);
            HWND owner = GetWindow(window, GW_OWNER);
            if (request.timed_out) {
                // 只关闭本次设置窗口拥有的对话框，包括原生框可能弹出的验证提示。
                while (owner && owner != request.owner) owner = GetWindow(owner, GW_OWNER);
                if (owner == request.owner && IsWindowVisible(window)) PostMessageW(window, WM_CLOSE, 0, 0);
                return TRUE;
            }
            if (owner != request.owner || !IsWindowVisible(window)) return TRUE;
            wchar_t title[64]{};
            GetWindowTextW(window, title, static_cast<int>(std::size(title)));
            if (wcscmp(title, L"选择程序、文件或文件夹") != 0) return TRUE;

            constexpr int filename_id = 1148; // 原生文件名组合框的控件编号。
            const HWND filename = child_with_id(window, filename_id);
            const HWND button = GetDlgItem(window, request.cancel ? IDCANCEL : IDOK);
            if (!filename || !button) return TRUE;
            if (!request.entered_path) {
                wchar_t class_name[32]{};
                GetClassNameW(filename, class_name, static_cast<int>(std::size(class_name)));
                const HWND edit = wcscmp(class_name, L"Edit") == 0 ? filename
                    : reinterpret_cast<HWND>(SendMessageW(filename, CBEM_GETEDITCONTROL, 0, 0));
                if (!edit) return TRUE;
                SetActiveWindow(window);
                SetFocus(edit);
                request.entered_path = SetWindowTextW(edit, request.path.c_str()) != FALSE;
                return FALSE;
            }
            if (!IsWindowEnabled(button)) return TRUE;
            // 由系统按钮发送点击通知，覆盖原生确认到设置窗口导入的完整路径。
            request.clicked = PostMessageW(button, BM_CLICK, 0, 0) != FALSE;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&request));
    }
};

void shortcut_picker_tests() {
    namespace fs = std::filesystem;
    GUID guid{};
    wchar_t unique[40]{};
    std::error_code error;
    const auto temporary = fs::temp_directory_path(error);
    if (error || FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, unique, static_cast<int>(std::size(unique)))) {
        expect(false, "为原生选择测试生成独立的临时路径");
        return;
    }
    const auto root = temporary / (std::wstring(L"smk-picker-") + unique);
    if (!fs::create_directory(root, error)) {
        expect(false, "创建原生选择测试临时目录");
        return;
    }
    struct RemoveTestDirectory {
        const fs::path& path; // 仅删除本用例独自创建的临时目录。
        ~RemoveTestDirectory() { std::error_code ignored; fs::remove_all(path, ignored); }
    } cleanup{root};

    const std::wstring marker = L" 原生选择测试 " + std::wstring(unique);
    const auto folder = root / (L"中文 文件夹" + marker);
    const auto document = root / (L"普通文件" + marker + L".txt");
    const auto extensionless = root / (L"无扩展名" + marker);
    const auto program = root / (L"测试程序" + marker + L".exe");
    const auto external_link = root / (L"外部快捷方式" + marker + L".lnk");
    wchar_t test_executable[MAX_PATH]{};
    const DWORD executable_size = GetModuleFileNameW(nullptr, test_executable, static_cast<DWORD>(std::size(test_executable)));
    if (!fs::create_directory(folder, error) || !std::ofstream(document) || !std::ofstream(extensionless)
        || !executable_size || executable_size >= std::size(test_executable)
        || !fs::copy_file(test_executable, program, error)) {
        expect(false, "准备中文目录、普通文件、无扩展名文件和测试程序");
        return;
    }
    constexpr wchar_t arguments[] = L"--picker-regression \"带 空格\"";
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> persist;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.GetAddressOf())))
        || FAILED(link.As(&persist)) || FAILED(link->SetPath(program.c_str()))
        || FAILED(link->SetArguments(arguments)) || FAILED(persist->Save(external_link.c_str(), TRUE))) {
        expect(false, "准备带自定义参数的外部 Windows 快捷方式");
        return;
    }

    smk::core::AppSettings model;
    model.wheel.extended_wheel.slots[0].mode = L"shortcut";
    std::optional<smk::core::AppSettings> saved;
    smk::ui::SettingsWindow settings;
    if (!settings.create(GetModuleHandleW(nullptr), [&](const smk::core::AppSettings& draft) {
            saved = draft;
            return saved;
        }, nullptr, L"原生选择测试")) {
        expect(false, "创建原生选择测试设置窗口");
        return;
    }
    settings.show(model);
    HWND window = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND candidate, LPARAM context) -> BOOL {
        wchar_t class_name[64]{};
        GetClassNameW(candidate, class_name, static_cast<int>(std::size(class_name)));
        if (!IsWindowVisible(candidate) || wcscmp(class_name, L"SuperMiddleKeyNativeSettings") != 0) return TRUE;
        *reinterpret_cast<HWND*>(context) = candidate;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&window));
    if (!window) {
        expect(false, "定位原生选择测试的设置窗口");
        return;
    }
    const HWND tab = FindWindowExW(window, nullptr, WC_TABCONTROLW, nullptr);
    const HWND action = child_with_id(window, 2035);
    if (!tab || !action) {
        expect(false, "定位原生选择测试的设置窗口和轮盘槽位");
        return;
    }
    const auto show_wheel = [&](const smk::core::AppSettings& model) {
        settings.show(model);
        TabCtrl_SetCurSel(tab, 1);
        NMHDR notification{tab, static_cast<UINT_PTR>(GetDlgCtrlID(tab)), TCN_SELCHANGE};
        SendMessageW(window, WM_NOTIFY, notification.idFrom, reinterpret_cast<LPARAM>(&notification));
        pump();
    };
    smk::windows::ManagedShortcutStore store;
    const auto verify = [&](const fs::path& target, bool cancel, const char* message) {
        show_wheel(model);
        saved.reset();
        const auto target_path = target.wstring();
        ShortcutDialogTest request{window, target_path, cancel};
        ShortcutDialogTest::active = &request;
        request.timer = SetTimer(nullptr, 0, 50, ShortcutDialogTest::tick);
        if (request.timer) {
            SendMessageW(GetParent(action), WM_COMMAND,
                MAKEWPARAM(GetDlgCtrlID(action), BN_CLICKED), reinterpret_cast<LPARAM>(action));
            KillTimer(nullptr, request.timer);
        }
        ShortcutDialogTest::active = nullptr;
        SendMessageW(window, WM_COMMAND, MAKEWPARAM(2001, BN_CLICKED), 0);
        expect(request.timer && request.clicked && !request.timed_out && saved.has_value(), message);
        if (!saved) return;

        const auto& binding = saved->wheel.extended_wheel.slots[0];
        const auto& shortcut = binding.shortcut_path;
        if (cancel) {
            expect(shortcut.empty(), "取消原生选择后保存仍保留空槽位");
        } else if (target == external_link) {
            const auto resolved = smk::windows::resolve_shortcut(shortcut);
            expect(shortcut == external_link.wstring() && resolved && resolved->arguments == arguments,
                "原生选择保留外部快捷方式原路径和启动参数");
        } else {
            const auto resolved = smk::windows::resolve_shortcut(shortcut);
            std::error_code comparison_error;
            expect(binding.enabled && store.is_managed(shortcut) && resolved
                && fs::equivalent(target, fs::path(resolved->target_path), comparison_error), message);
        }

        if (!cancel && target == folder && !shortcut.empty()) {
            show_wheel(*saved);
            wchar_t button_text[16]{};
            GetWindowTextW(action, button_text, static_cast<int>(std::size(button_text)));
            expect(wcscmp(button_text, L"清除") == 0, "重新打开设置后文件夹绑定仍然显示为已选择");
            // 同一窗口的再次激活保留草稿。关闭本例后才能载入下一份独立测试模型。
            SendMessageW(window, WM_CLOSE, 0, 0); pump();
        }
        // 仅清理本次测试创建并保存的受管快捷方式，不扫描其他用户绑定。
        if (fs::path(shortcut).stem().wstring().ends_with(marker)) store.reconcile(*saved, {}, {});
    };
    verify(folder, false, "使用原生确认按钮将中文空格目录绑定为受管快捷方式");
    verify(document, false, "使用原生确认按钮绑定普通文件");
    verify(extensionless, false, "默认文件筛选允许绑定无扩展名文件");
    verify(program, false, "使用原生确认按钮绑定测试程序");
    verify(external_link, false, "使用原生确认按钮选择带参数的外部快捷方式");
    verify(folder, true, "填入目录后取消原生选择框");
}

bool client_has_drawn_pixels(HWND window) {
    if (!window || !IsWindowVisible(window)) return false;
    RECT bounds{};
    GetClientRect(window, &bounds);
    if (bounds.right <= 0 || bounds.bottom <= 0) return false;
    HDC dc = GetDC(window);
    if (!dc) return false;
    bool found = false;
    constexpr int samples = 8;
    const int width = static_cast<int>(bounds.right);
    const int height = static_cast<int>(bounds.bottom);
    for (int row = 0; row < samples && !found; ++row) {
        const int y = std::clamp((row * 2 + 1) * height / (samples * 2), 0, height - 1);
        for (int column = 0; column < samples; ++column) {
            const int x = std::clamp((column * 2 + 1) * width / (samples * 2), 0, width - 1);
            const COLORREF pixel = GetPixel(dc, x, y);
            if (pixel != CLR_INVALID && pixel != RGB(0, 0, 0)
                && pixel != RGB(0x06, 0x10, 0x1F)
                && pixel != RGB(0x0E, 0x1D, 0x31)) {
                found = true;
                break;
            }
        }
    }
    ReleaseDC(window, dc);
    return found;
}

bool client_corners_avoid_system_white(HWND window) {
    if (!window) return false;
    RECT bounds{};
    GetClientRect(window, &bounds);
    if (bounds.right < 2 || bounds.bottom < 2) return false;
    HDC screen = GetDC(window);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, bounds.right, bounds.bottom);
    const HGDIOBJ previous = SelectObject(memory, bitmap);
    PatBlt(memory, 0, 0, bounds.right, bounds.bottom, WHITENESS);
    SendMessageW(window, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(memory), PRF_CLIENT);
    const std::array<POINT, 4> points{{
        {0, 0}, {bounds.right - 1, 0}, {0, bounds.bottom - 1},
        {bounds.right - 1, bounds.bottom - 1},
    }};
    bool valid = true;
    for (const auto point : points) {
        const COLORREF pixel = GetPixel(memory, point.x, point.y);
        if (pixel == CLR_INVALID || (GetRValue(pixel) > 245
            && GetGValue(pixel) > 245 && GetBValue(pixel) > 245)) {
            valid = false;
            break;
        }
    }
    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(window, screen);
    return valid;
}

bool inside(const smk::ui::UiRect& outer, const smk::ui::UiRect& inner) {
    constexpr double epsilon = 0.01;
    return inner.x + epsilon >= outer.x && inner.y + epsilon >= outer.y
        && inner.right() <= outer.right() + epsilon && inner.bottom() <= outer.bottom() + epsilon;
}

bool overlaps(const smk::ui::UiRect& left, const smk::ui::UiRect& right) {
    return left.x < right.right() && left.right() > right.x
        && left.y < right.bottom() && left.bottom() > right.y;
}

class FakeUpdateController final : public smk::updater::UpdateController {
public:
    void set_observer(Observer observer) override {
        observer_ = std::move(observer);
        if (observer_) observer_(state_);
    }
    smk::updater::UpdateViewState state() const override { return state_; }
    void check() override { ++checks; }
    void download_or_resume() override { ++downloads; }
    void pause() override { ++pauses; }
    void continue_in_background() override { ++backgrounds; }
    void cancel() override { ++cancels; }
    void set_acceleration(bool enabled) override { state_.acceleration = enabled; }
    void next_node() override { ++node_switches; }
    bool install() override { ++installs; return true; }
    void settings_closed() override {}
    void emit(smk::updater::UpdateViewState state) {
        state_ = std::move(state);
        if (observer_) observer_(state_);
    }
    [[nodiscard]] bool has_observer() const noexcept { return static_cast<bool>(observer_); }

    int checks = 0;
    int downloads = 0;
    int pauses = 0;
    int backgrounds = 0;
    int cancels = 0;
    int node_switches = 0;
    int installs = 0;

private:
    Observer observer_{};
    smk::updater::UpdateViewState state_{smk::updater::UpdateState::idle,
        {}, {}, L"点击“检查更新”获取最新版本。"};
};

void layout_contract_tests() {
    constexpr std::array<std::pair<double, double>, 3> sizes{{
        {760.0, 640.0}, {960.0, 720.0}, {1536.0, 864.0},
    }};
    for (const auto [width, height] : sizes) {
        const auto chrome = smk::ui::make_settings_chrome_layout(width, height);
        expect(std::abs(chrome.title_bar.height - 44.0) < 0.01
            && std::abs(chrome.tab_bar.height - 52.0) < 0.01,
            "settings chrome keeps the 44/52 DIP title and tab bands");
        expect(std::abs(chrome.footer.bottom() - height) < 0.01
            && chrome.page_viewport.bottom() < chrome.footer.y,
            "responsive settings layout always keeps the footer below page content");
        expect(inside(chrome.footer, chrome.save_button) && inside(chrome.footer, chrome.close_button),
            "save and close remain inside the fixed footer at every supported size");
        for (const auto& tab : chrome.tabs)
            expect(inside(chrome.tab_bar, tab), "all three tabs remain inside the tab band");

        const auto basic = smk::ui::make_basic_page_layout(chrome.page_viewport.width);
        expect(basic.switches.size() == 5 && basic.content_height >= 542.0,
            "basic settings layout reserves a fifth switch row for spreadsheet text cleaning");
        expect(inside(basic.card, basic.six_sectors_radio) && inside(basic.card, basic.eight_sectors_radio)
            && basic.six_sectors_radio.y == basic.eight_sectors_radio.y
            && basic.six_sectors_radio.right() < basic.eight_sectors_radio.x,
            "六扇区和八扇区单选项同行排列且保留间距");
        for (std::size_t index = 0; index < basic.sliders.size(); ++index)
            expect(inside(basic.card, basic.sliders[index]) && inside(basic.card, basic.values[index]),
                "basic slider and value panels remain within their card");
        expect(basic.clipboard_card.y >= basic.card.bottom() + 16.0
            && basic.startup_card.y >= basic.clipboard_card.bottom() + 16.0
            && basic.content_height >= basic.startup_card.bottom(),
            "基础设置的三个分组保留间距，滚动范围包含最后一个分组");
        for (std::size_t index = 0; index < basic.rows.size(); ++index) {
            const auto& row = basic.rows[index];
            const auto& icon = basic.icons[index];
            const auto& toggle = basic.switches[index];
            expect(inside(index < 3 ? basic.clipboard_card : basic.startup_card, row)
                && inside(row, icon) && inside(row, toggle)
                && inside(row, basic.titles[index]) && inside(row, basic.descriptions[index]),
                "设置行的图标、名称、说明和开关均位于所属卡片内");
            expect(std::abs(icon.y + icon.height / 2.0 - (toggle.y + toggle.height / 2.0)) < 0.01
                && std::abs(row.y + row.height / 2.0 - (toggle.y + toggle.height / 2.0)) < 0.01,
                "每行图标和开关共享同一条垂直中心线");
            expect(basic.descriptions[index].right() + 20.0 <= toggle.x
                && !overlaps(basic.titles[index], basic.descriptions[index]),
                "名称、说明与开关保持独立空间");
            if (index > 0)
                expect(!overlaps(row, basic.rows[index - 1]), "相邻设置行不会重叠");
        }
        expect(inside(basic.clipboard_card, basic.line_break_row)
            && inside(basic.line_break_row, basic.line_break_title)
            && inside(basic.line_break_row, basic.line_break_description)
            && inside(basic.line_break_row, basic.line_break_switch)
            && basic.line_break_row.y == basic.rows[2].bottom()
            && basic.line_break_row.x > basic.rows[2].x
            && basic.line_break_row.height < basic.rows[2].height,
            "换行清洗紧贴父设置下方，缩进显示且行高更小");
        expect(basic.line_break_switch.height < basic.switches[2].height
            && basic.line_break_switch.right() == basic.switches[2].right()
            && !overlaps(basic.line_break_description, basic.line_break_switch),
            "子开关更小并与父开关右边缘对齐，说明不会覆盖开关");

        const auto wheel = smk::ui::make_wheel_page_layout(
            chrome.page_viewport.width, chrome.page_viewport.height);
        expect(inside(wheel.preview_card, wheel.preview),
            "twelve-slot preview remains within its card without DPI clipping");
        expect(std::abs(wheel.preview.width - 360.0) < 0.01
            && std::abs(wheel.preview.height - 360.0) < 0.01,
            "settings preview keeps the managed fixed 360-DIP canvas at every window size");
        expect(std::abs(wheel.preview.x - (chrome.page_viewport.width - 360.0) / 2.0) < 0.01,
            "settings preview remains horizontally centered instead of shrinking responsively");
        expect(wheel.editor_card.y >= wheel.preview_card.bottom()
            && wheel.hotkey_content_height <= wheel.shortcut_content_height,
            "slot editor follows the preview and shortcut mode owns the longer scroll extent");

        for (const auto presentation : {
                smk::ui::AboutUpdatePresentation::compact,
                smk::ui::AboutUpdatePresentation::release,
                smk::ui::AboutUpdatePresentation::transfer,
                smk::ui::AboutUpdatePresentation::completed,
                smk::ui::AboutUpdatePresentation::launching}) {
            const auto about = smk::ui::make_about_page_layout(
                chrome.page_viewport.width, chrome.page_viewport.height, presentation);
            expect(about.product_card.y >= about.update_card.bottom() + 15.99,
                "about product card follows the state-sized update card");
            expect(inside(about.update_card, about.update_status)
                && about.product_card.bottom() <= about.content_height + 0.01,
                "about status and product card stay within the page extent");
            if (presentation == smk::ui::AboutUpdatePresentation::release) {
                expect(inside(about.update_card, about.check_update)
                    && inside(about.update_card, about.install_update)
                    && inside(about.update_card, about.acceleration)
                    && inside(about.update_card, about.release_notes_card),
                    "available update controls and notes stay inside the update card");
                expect(!overlaps(about.check_update, about.install_update),
                    "available update actions do not overlap");
            }
            if (presentation == smk::ui::AboutUpdatePresentation::transfer) {
                const std::array actions{about.pause_resume, about.background, about.switch_node, about.cancel};
                for (const auto& action : actions)
                    expect(inside(about.update_card, action), "download controls stay inside the update card");
                for (std::size_t left = 0; left < actions.size(); ++left)
                    for (std::size_t right = left + 1; right < actions.size(); ++right)
                        expect(!overlaps(actions[left], actions[right]), "download controls never overlap");
                expect(inside(about.update_card, about.progress)
                    && inside(about.update_card, about.release_notes_card),
                    "download progress and notes stay inside the expanded update card");
            }
            if (presentation == smk::ui::AboutUpdatePresentation::completed) {
                expect(!overlaps(about.progress, about.check_update)
                    && !overlaps(about.progress, about.install_update),
                    "completed update actions are placed below the progress bar");
            }
        }
    }

    for (const unsigned dpi : {96u, 120u, 144u, 192u}) {
        const auto chrome = smk::ui::make_settings_chrome_layout(960.0, 720.0);
        const double scale = dpi / 96.0;
        const auto physical_footer_bottom = std::lround(chrome.footer.bottom() * scale);
        expect(physical_footer_bottom == std::lround(720.0 * scale),
            "DIP layout converts exactly once at 100/125/150/200 percent DPI");
    }
}
}

int main() {
    layout_contract_tests();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(OleInitialize(nullptr))) return EXIT_FAILURE;
    shortcut_picker_tests();
    bool saved = false;
    bool allow_save = true;
    smk::core::AppSettings saved_settings;
    FakeUpdateController update_controller;
    {
        smk::ui::SettingsWindow settings;
        expect(settings.create(GetModuleHandleW(nullptr), [&](const smk::core::AppSettings& value) {
            saved = true; saved_settings = value;
            return allow_save ? std::optional<smk::core::AppSettings>(value) : std::nullopt;
        }, &update_controller, L"2.0.0（测试）"),
            "settings window creates");
        smk::core::AppSettings model;
        model.wheel.extended_wheel.slots[0].name = L"测试槽位";
        settings.show(model);
        // 只定位当前测试线程创建的窗口，避免已运行的正式程序干扰检查。
        HWND window = nullptr;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND candidate, LPARAM context) -> BOOL {
            wchar_t class_name[64]{};
            GetClassNameW(candidate, class_name, static_cast<int>(std::size(class_name)));
            if (wcscmp(class_name, L"SuperMiddleKeyNativeSettings") != 0) return TRUE;
            *reinterpret_cast<HWND*>(context) = candidate;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&window));
        expect(window && IsWindowVisible(window), "settings window becomes visible");
        const auto validate_visible_control_pixels = [&] {
            for (const auto [id, message] : std::array{
                std::pair{2010, "六扇区单选项在交互前完成绘制"},
                std::pair{2011, "八扇区单选项在交互前完成绘制"},
                std::pair{2016, "quick-copy switch is painted before any interaction"},
            }) {
                expect(client_has_drawn_pixels(child_with_id(window, id)), message);
            }
            int value_panels = 0;
            EnumChildWindows(window, [](HWND child, LPARAM context) -> BOOL {
                wchar_t class_name[32]{};
                GetClassNameW(child, class_name, static_cast<int>(std::size(class_name)));
                const auto style = static_cast<DWORD>(GetWindowLongPtrW(child, GWL_STYLE));
                if (wcscmp(class_name, L"Static") == 0 && (style & SS_TYPEMASK) == SS_OWNERDRAW
                    && IsWindowVisible(child) && client_has_drawn_pixels(child)) {
                    ++*reinterpret_cast<int*>(context);
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&value_panels));
            expect(value_panels >= 3, "all basic value panels are painted before any interaction");
        };
        const auto validate_combo_popup = [&](HWND combo, int expected_items, const char* message) {
            expect(combo != nullptr, message);
            if (!combo) return;
            SendMessageW(combo, CB_SHOWDROPDOWN, TRUE, 0);
            pump();
            COMBOBOXINFO information{sizeof(information)};
            RECT list_bounds{};
            const bool available = GetComboBoxInfo(combo, &information) != FALSE
                && information.hwndList != nullptr
                && GetWindowRect(information.hwndList, &list_bounds) != FALSE;
            const UINT combo_dpi = GetDpiForWindow(combo);
            const int minimum_height = MulDiv(expected_items * 34, static_cast<int>(combo_dpi), 96);
            expect(available && IsWindowVisible(information.hwndList)
                && list_bounds.bottom - list_bounds.top >= minimum_height, message);
            RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            pump();
            RECT after_repaint{};
            expect(IsWindowVisible(information.hwndList)
                && GetWindowRect(information.hwndList, &after_repaint)
                && EqualRect(&list_bounds, &after_repaint),
                "root repaint does not cover an open combo popup");
            SendMessageW(combo, CB_SHOWDROPDOWN, FALSE, 0);
            pump();
        };
        validate_visible_control_pixels();
        expect(child_with_id(window, 2012) == nullptr, "扇区数量已移除下拉控件");
        expect((GetWindowLongPtrW(window, GWL_STYLE) & WS_CLIPCHILDREN) != 0,
            "settings root excludes child windows from parent painting");
        const auto hover_caption_item = [&](int item) {
            RECT client{};
            GetClientRect(window, &client);
            const UINT dpi = GetDpiForWindow(window);
            const auto chrome = smk::ui::make_settings_chrome_layout(
                client.right * 96.0 / std::max(1u, dpi), client.bottom * 96.0 / std::max(1u, dpi));
            const smk::ui::UiRect items[]{chrome.minimize_button, chrome.maximize_button, chrome.close_caption_button};
            const auto& bounds = items[static_cast<std::size_t>(item)];
            const int x = static_cast<int>(std::lround((bounds.x + bounds.width / 2.0) * dpi / 96.0));
            const int y = static_cast<int>(std::lround((bounds.y + bounds.height / 2.0) * dpi / 96.0));
            SendMessageW(window, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
            pump();
        };
        for (int item = 0; item < 3; ++item) {
            hover_caption_item(item);
            validate_visible_control_pixels();
        }
        SendMessageW(window, WM_MOUSELEAVE, 0, 0);
        pump();
        validate_visible_control_pixels();
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        pump();
        validate_visible_control_pixels();
        HWND basic_page = GetParent(GetParent(child_with_id(window, 2010)));
        RedrawWindow(basic_page, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        pump();
        validate_visible_control_pixels();
        wchar_t* initial_hold = nullptr;
        std::size_t initial_hold_length = 0;
        if (_wdupenv_s(&initial_hold, &initial_hold_length, L"SMK_SETTINGS_TEST_INITIAL_HOLD_MS") == 0
            && initial_hold) {
            const DWORD duration = static_cast<DWORD>(std::max(0, _wtoi(initial_hold)));
            free(initial_hold);
            std::cout << "settings_hwnd=" << reinterpret_cast<std::uintptr_t>(window) << '\n' << std::flush;
            const ULONGLONG deadline = GetTickCount64() + duration;
            while (GetTickCount64() < deadline) { pump(); Sleep(15); }
        }
        const auto validate_current_footer = [&] {
            RECT client{}; GetClientRect(window, &client);
            for (const int id : {2001, 2002}) {
                HWND button = child_with_id(window, id);
                RECT bounds{}; GetWindowRect(button, &bounds);
                MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&bounds), 2);
                expect(IsWindowVisible(button) && bounds.bottom <= client.bottom,
                    "footer buttons remain visible after resizing");
            }
        };
        const auto validate_footer = [&](int width_dip, int height_dip) {
            const UINT dpi = GetDpiForWindow(window);
            SetWindowPos(window, nullptr, 0, 0, MulDiv(width_dip, static_cast<int>(dpi), 96),
                MulDiv(height_dip, static_cast<int>(dpi), 96),
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            pump();
            validate_current_footer();
        };
        validate_footer(760, 640);
        ShowWindow(window, SW_MAXIMIZE); pump();
        validate_current_footer();
        ShowWindow(window, SW_RESTORE); pump();
        validate_footer(960, 720);
        // 验证下方分组滚动后真正可见，避免将移出视口的控件误判成绘制失败。
        SendMessageW(basic_page, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-20 * WHEEL_DELTA)), 0);
        settle_scroll();
        RECT basic_viewport{};
        GetClientRect(basic_page, &basic_viewport);
        for (const int id : {2016, 2017, 2020, 2021, 2018, 2019}) {
            const HWND toggle = child_with_id(window, id);
            RECT bounds{};
            GetWindowRect(toggle, &bounds);
            MapWindowPoints(nullptr, basic_page, reinterpret_cast<POINT*>(&bounds), 2);
            expect(bounds.top >= 0 && bounds.bottom <= basic_viewport.bottom
                && client_has_drawn_pixels(toggle), "滚动后基础开关与换行子开关完整显示并正确绘制");
        }
        SendMessageW(basic_page, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(20 * WHEEL_DELTA)), 0);
        settle_scroll();
        HWND tab = FindWindowExW(window, nullptr, WC_TABCONTROLW, nullptr);
        expect(tab && TabCtrl_GetItemCount(tab) == 3, "settings window exposes three tabs");
        const auto activate_tab = [&](int selected) {
            TabCtrl_SetCurSel(tab, selected);
            NMHDR notification{tab, static_cast<UINT_PTR>(GetDlgCtrlID(tab)), TCN_SELCHANGE};
            SendMessageW(window, WM_NOTIFY, notification.idFrom, reinterpret_cast<LPARAM>(&notification));
        };
        activate_tab(1);
        const auto validate_wheel_control_pixels = [&] {
            for (const auto [id, message] : std::array{
                std::pair{2030, "extended-wheel switch is painted on the first wheel-page frame"},
                std::pair{2031, "breakout slider is painted on the first wheel-page frame"},
                std::pair{2032, "extended-wheel preview remains painted"},
            }) {
                expect(client_has_drawn_pixels(child_with_id(window, id)), message);
            }
        };
        validate_wheel_control_pixels();
        for (int item = 0; item < 3; ++item) {
            hover_caption_item(item);
            validate_wheel_control_pixels();
        }
        const HWND wheel_page = GetParent(GetParent(child_with_id(window, 2030)));
        SendMessageW(wheel_page, WM_MOUSEWHEEL,
            MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), 0);
        SendMessageW(wheel_page, WM_MOUSEWHEEL,
            MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), 0);
        settle_scroll();
        HWND slot_mode = child_with_id(window, 2033);
        expect(client_has_drawn_pixels(slot_mode),
            "slot mode is painted after scrolling below the fixed-size preview");
        validate_combo_popup(slot_mode, 2,
            "slot-mode combo exposes both rows after the page scrolls");
        if (slot_mode) {
            SendMessageW(slot_mode, CB_SETCURSEL, 1, 0);
            SendMessageW(GetParent(slot_mode), WM_COMMAND,
                MAKEWPARAM(2033, CBN_SELCHANGE), reinterpret_cast<LPARAM>(slot_mode));
            pump();
            validate_combo_popup(child_with_id(window, 2036), 2,
                "second-trigger combo exposes both rows in shortcut mode");
        }
        expect(client_has_drawn_pixels(child_with_id(window, 2035)),
            "slot action is painted after its editor scrolls into view");
        expect(client_corners_avoid_system_white(child_with_id(window, 2035)),
            "slot action paints its corners without a transient system-white button frame");
        expect(client_has_drawn_pixels(child_with_id(window, 2038)),
            "slot value is painted after its editor scrolls into view");
        if (HWND slot_value = child_with_id(window, 2038)) {
            smk::windows::ShortcutDropRegistration duplicate_drop_target;
            HRESULT drop_result = S_OK;
            expect(!duplicate_drop_target.register_window(slot_value, {}, &drop_result)
                && drop_result == DRAGDROP_E_ALREADYREGISTERED,
                "slot value owns a native OLE shortcut drop target");
        }
        activate_tab(2);
        expect(client_has_drawn_pixels(child_with_id(window, 2040)),
            "repository action is painted on the first about-page frame");
        for (int item = 0; item < 3; ++item) {
            hover_caption_item(item);
            expect(client_has_drawn_pixels(child_with_id(window, 2040)),
                "repository action remains painted across caption hover transitions");
        }
        const auto emit_update = [&](smk::updater::UpdateViewState state) {
            update_controller.emit(std::move(state));
            pump();
        };
        const auto visible = [&](int id) {
            HWND control = child_with_id(window, id);
            return control && IsWindowVisible(control);
        };
        const std::wstring long_notes = [] {
            std::wstring value;
            for (int index = 0; index < 36; ++index)
                value += L"更新日志段落：修复下载状态、节点切换和界面布局，并保持中文内容完整换行。\r\n";
            return value;
        }();
        smk::updater::UpdateViewState available{smk::updater::UpdateState::available};
        available.version = L"2.0.1";
        available.release_notes = long_notes;
        available.status = L"发现新版本 2.0.1。确认说明后可开始下载。";
        available.acceleration = true;
        emit_update(available);
        expect(visible(2041) && visible(2042) && visible(2047)
            && !visible(2043) && !visible(2046),
            "available update expands check, download, acceleration and release-note controls");
        expect(client_corners_avoid_system_white(child_with_id(window, 2041))
            && client_corners_avoid_system_white(child_with_id(window, 2042)),
            "update action state changes never expose system-white button pixels");
        wchar_t* about_hold = nullptr;
        std::size_t about_hold_length = 0;
        if (_wdupenv_s(&about_hold, &about_hold_length, L"SMK_SETTINGS_TEST_ABOUT_HOLD_MS") == 0
            && about_hold) {
            const DWORD duration = static_cast<DWORD>(std::max(0, _wtoi(about_hold)));
            free(about_hold);
            std::cout << "settings_hwnd=" << reinterpret_cast<std::uintptr_t>(window) << '\n' << std::flush;
            const ULONGLONG deadline = GetTickCount64() + duration;
            while (GetTickCount64() < deadline) { pump(); Sleep(15); }
        }

        HWND about_page = GetParent(GetParent(child_with_id(window, 2041)));
        HWND repository = child_with_id(window, 2040);
        RECT about_page_bounds{}; GetClientRect(about_page, &about_page_bounds);
        const UINT about_dpi = GetDpiForWindow(about_page);
        const auto available_layout = smk::ui::make_about_page_layout(
            about_page_bounds.right * 96.0 / std::max(1u, about_dpi),
            about_page_bounds.bottom * 96.0 / std::max(1u, about_dpi),
            smk::ui::AboutUpdatePresentation::release);
        POINT notes_point{
            MulDiv(static_cast<int>(std::lround((available_layout.release_notes.x + 20.0) * 96.0)),
                static_cast<int>(about_dpi), 96 * 96),
            MulDiv(static_cast<int>(std::lround((available_layout.release_notes.y + 40.0) * 96.0)),
                static_cast<int>(about_dpi), 96 * 96)};
        ClientToScreen(about_page, &notes_point);
        RECT repository_before{}; GetWindowRect(repository, &repository_before);
        SendMessageW(about_page, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)),
            MAKELPARAM(notes_point.x, notes_point.y));
        settle_scroll();
        RECT repository_after_note_scroll{}; GetWindowRect(repository, &repository_after_note_scroll);
        expect(EqualRect(&repository_before, &repository_after_note_scroll),
            "mouse wheel over overflowing release notes scrolls the nested log before the page");
        const int track_x = MulDiv(static_cast<int>(std::lround(
            (available_layout.release_notes_scroll_track.x + 2.0) * 96.0)),
            static_cast<int>(about_dpi), 96 * 96);
        const int track_top = MulDiv(static_cast<int>(std::lround(
            available_layout.release_notes_scroll_track.y * 96.0)),
            static_cast<int>(about_dpi), 96 * 96);
        const int track_bottom = MulDiv(static_cast<int>(std::lround(
            available_layout.release_notes_scroll_track.bottom() * 96.0)),
            static_cast<int>(about_dpi), 96 * 96);
        SendMessageW(about_page, WM_LBUTTONDOWN, MK_LBUTTON,
            MAKELPARAM(track_x, track_bottom - 2));
        SendMessageW(about_page, WM_LBUTTONDOWN, MK_LBUTTON,
            MAKELPARAM(track_x, track_bottom - 14));
        expect(GetCapture() == about_page, "release-note scrollbar thumb captures drag input");
        SendMessageW(about_page, WM_MOUSEMOVE, MK_LBUTTON,
            MAKELPARAM(track_x, track_top + 14));
        SendMessageW(about_page, WM_LBUTTONUP, 0,
            MAKELPARAM(track_x, track_top + 14));
        pump();
        RECT repository_after_note_drag{}; GetWindowRect(repository, &repository_after_note_drag);
        expect(EqualRect(&repository_before, &repository_after_note_drag) && GetCapture() != about_page,
            "release-note scrollbar drag stays nested and releases mouse capture");
        for (int index = 0; index < 48; ++index)
            SendMessageW(about_page, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)),
                MAKELPARAM(notes_point.x, notes_point.y));
        settle_scroll();
        RECT repository_after_boundary{}; GetWindowRect(repository, &repository_after_boundary);
        expect(repository_after_boundary.top < repository_before.top,
            "release-note wheel input transfers to page scrolling after the nested log reaches its boundary");

        smk::updater::UpdateViewState downloading = available;
        downloading.state = smk::updater::UpdateState::downloading;
        downloading.status = L"正在下载更新。";
        downloading.received = 4 * 1024 * 1024;
        downloading.total = 16 * 1024 * 1024;
        downloading.bytes_per_second = 2 * 1024 * 1024;
        downloading.node = L"GitHub";
        downloading.connections = 4;
        emit_update(downloading);
        expect(!visible(2041) && !visible(2042) && visible(2043)
            && visible(2044) && visible(2045) && visible(2046) && !visible(2047),
            "download state exposes the complete aligned transfer action set");

        auto paused = downloading;
        paused.state = smk::updater::UpdateState::paused;
        paused.status = L"下载已暂停。";
        emit_update(paused);
        wchar_t pause_text[64]{};
        GetWindowTextW(child_with_id(window, 2043), pause_text, static_cast<int>(std::size(pause_text)));
        expect(std::wstring(pause_text) == L"继续下载", "paused update changes the primary transfer action to resume");

        auto completed = downloading;
        completed.state = smk::updater::UpdateState::completed;
        completed.received = completed.total;
        completed.status = L"下载和校验完成，点击“立即安装”。";
        emit_update(completed);
        expect(visible(2041) && visible(2042) && !visible(2043) && !visible(2047),
            "completed update shows install without leaving transfer controls visible");

        auto failed = available;
        failed.state = smk::updater::UpdateState::failed;
        failed.status = L"下载失败，可直接重试。";
        emit_update(failed);
        wchar_t retry_text[64]{};
        GetWindowTextW(child_with_id(window, 2042), retry_text, static_cast<int>(std::size(retry_text)));
        expect(visible(2042) && std::wstring(retry_text) == L"重新下载",
            "failed update retains release details and exposes a direct retry action");
        const int downloads_before_retry = update_controller.downloads;
        SendMessageW(window, WM_COMMAND, MAKEWPARAM(2042, BN_CLICKED),
            reinterpret_cast<LPARAM>(child_with_id(window, 2042)));
        expect(update_controller.downloads == downloads_before_retry + 1,
            "retry action reuses the retained release without another update check");

        auto cancelled = available;
        cancelled.state = smk::updater::UpdateState::cancelled;
        cancelled.status = L"下载已取消。";
        emit_update(cancelled);
        GetWindowTextW(child_with_id(window, 2042), retry_text, static_cast<int>(std::size(retry_text)));
        expect(visible(2042) && std::wstring(retry_text) == L"重新下载",
            "cancelled update also retains release details and retry controls");

        auto launching = completed;
        launching.state = smk::updater::UpdateState::launching;
        launching.status = L"更新助理已启动，程序即将退出…";
        emit_update(launching);
        expect(!visible(2041) && !visible(2042) && !visible(2043) && !visible(2047),
            "launching state collapses every action while the updater takes over");

        smk::updater::UpdateViewState checking{smk::updater::UpdateState::checking};
        checking.status = L"正在检查更新…";
        checking.acceleration = true;
        emit_update(checking);
        expect(visible(2041) && !IsWindowEnabled(child_with_id(window, 2041))
            && !visible(2042) && !visible(2047),
            "checking state collapses optional controls and keeps one disabled primary action");
        smk::updater::UpdateViewState disabled{smk::updater::UpdateState::disabled};
        disabled.status = L"原生更新能力验证中，正式 Release 暂未开放。";
        emit_update(disabled);
        expect(visible(2041) && !IsWindowEnabled(child_with_id(window, 2041))
            && !visible(2042) && !visible(2047),
            "release-disabled state keeps the compact status card without active update controls");
        activate_tab(0);
        validate_visible_control_pixels();
        pump();
        bool preview_found = false;
        EnumChildWindows(window, [](HWND child, LPARAM context) -> BOOL {
            wchar_t name[128]{}; GetClassNameW(child, name, static_cast<int>(std::size(name)));
            if (wcscmp(name, L"SuperMiddleKeySettingsPreview") == 0) { *reinterpret_cast<bool*>(context) = true; return FALSE; }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&preview_found));
        expect(preview_found, "wheel settings page owns a Direct2D preview window");
        HWND quick_copy = child_with_id(window, 2016);
        expect(quick_copy != nullptr, "basic page exposes the quick-copy switch");
        if (quick_copy) {
            const auto before = SendMessageW(quick_copy, BM_GETCHECK, 0, 0);
            SendMessageW(GetParent(quick_copy), WM_COMMAND, MAKEWPARAM(2016, BN_CLICKED), reinterpret_cast<LPARAM>(quick_copy)); pump();
            expect(SendMessageW(quick_copy, BM_GETCHECK, 0, 0) != before, "page command forwarding toggles owner-drawn switches");
        }
        HWND clean_spreadsheet_text = child_with_id(window, 2020);
        HWND clean_line_breaks = child_with_id(window, 2021);
        expect(clean_line_breaks && !IsWindowEnabled(clean_line_breaks)
            && SendMessageW(clean_line_breaks, BM_GETCHECK, 0, 0) == BST_UNCHECKED,
            "父清洗默认关闭时，换行子选项未选中且禁用");
        expect(clean_spreadsheet_text != nullptr,
            "basic page exposes the spreadsheet text cleaning switch");
        if (clean_spreadsheet_text) {
            SendMessageW(clean_spreadsheet_text, BM_SETCHECK, BST_CHECKED, 0);
            pump();
            expect(SendMessageW(clean_spreadsheet_text, BM_GETCHECK, 0, 0) == BST_CHECKED,
                "spreadsheet text cleaning switch accepts the enabled state");
            expect(IsWindowEnabled(clean_line_breaks), "开启父清洗后，换行子选项可操作");
            const auto click_cleaner = [&](HWND control) {
                SendMessageW(GetParent(control), WM_COMMAND,
                    MAKEWPARAM(GetDlgCtrlID(control), BN_CLICKED), reinterpret_cast<LPARAM>(control));
                pump();
            };
            click_cleaner(clean_line_breaks);
            expect(SendMessageW(clean_line_breaks, BM_GETCHECK, 0, 0) == BST_CHECKED,
                "换行清洗子开关可独立开启");
            click_cleaner(clean_spreadsheet_text);
            expect(!IsWindowEnabled(clean_line_breaks)
                && SendMessageW(clean_line_breaks, BM_GETCHECK, 0, 0) == BST_UNCHECKED,
                "关闭父清洗会立即取消子选项并禁用");
            click_cleaner(clean_line_breaks);
            expect(SendMessageW(clean_line_breaks, BM_GETCHECK, 0, 0) == BST_UNCHECKED,
                "禁用状态下的子开关通知不会重新开启清洗");
            click_cleaner(clean_spreadsheet_text);
            expect(IsWindowEnabled(clean_line_breaks)
                && SendMessageW(clean_line_breaks, BM_GETCHECK, 0, 0) == BST_UNCHECKED,
                "重新开启父清洗不会自动恢复子选项");
            click_cleaner(clean_line_breaks);
        }
        const HWND six_sectors = child_with_id(window, 2010);
        const HWND eight_sectors = child_with_id(window, 2011);
        expect(six_sectors && eight_sectors && Button_GetCheck(six_sectors) == BST_CHECKED
            && Button_GetCheck(eight_sectors) == BST_UNCHECKED, "新配置默认选中六扇区");
        SendMessageW(eight_sectors, BM_CLICK, 0, 0); pump();
        expect(Button_GetCheck(six_sectors) == BST_UNCHECKED
            && Button_GetCheck(eight_sectors) == BST_CHECKED, "点击八扇区后与六扇区互斥");
        SendMessageW(six_sectors, BM_CLICK, 0, 0); pump();
        expect(Button_GetCheck(six_sectors) == BST_CHECKED
            && Button_GetCheck(eight_sectors) == BST_UNCHECKED, "再次切换可选回六扇区");
        wchar_t* requested_tab = nullptr;
        std::size_t requested_tab_length = 0;
        if (_wdupenv_s(&requested_tab, &requested_tab_length, L"SMK_SETTINGS_TEST_TAB") == 0 && requested_tab) {
            const int selected = std::clamp(_wtoi(requested_tab), 0, 2);
            free(requested_tab);
            activate_tab(selected);
            pump();
        }
        wchar_t* hold = nullptr;
        std::size_t hold_length = 0;
        if (_wdupenv_s(&hold, &hold_length, L"SMK_SETTINGS_TEST_HOLD_MS") == 0 && hold) {
            const DWORD duration = static_cast<DWORD>(std::max(0, _wtoi(hold)));
            free(hold);
            std::cout << "settings_hwnd=" << reinterpret_cast<std::uintptr_t>(window) << '\n' << std::flush;
            const ULONGLONG deadline = GetTickCount64() + duration;
            while (GetTickCount64() < deadline) { pump(); Sleep(15); }
        }
        HWND slot_name = child_with_id(window, 2034);
        expect(slot_name != nullptr, "slot editor exposes the custom-name field");
        if (slot_name && slot_mode) {
            RECT page_bounds{};
            GetClientRect(wheel_page, &page_bounds);
            const UINT page_dpi = GetDpiForWindow(wheel_page);
            const auto wheel_layout = smk::ui::make_wheel_page_layout(
                page_bounds.right * 96.0 / std::max(1u, page_dpi),
                page_bounds.bottom * 96.0 / std::max(1u, page_dpi));
            RECT mode_bounds{};
            GetWindowRect(slot_mode, &mode_bounds);
            MapWindowPoints(nullptr, wheel_page, reinterpret_cast<POINT*>(&mode_bounds), 2);
            const double scroll = wheel_layout.slot_mode.y
                - mode_bounds.top * 96.0 / std::max(1u, page_dpi);
            const auto validate_edit_center = [&](HWND edit, const smk::ui::UiRect& frame,
                                                   const char* message) {
                RECT edit_bounds{};
                GetWindowRect(edit, &edit_bounds);
                MapWindowPoints(nullptr, wheel_page, reinterpret_cast<POINT*>(&edit_bounds), 2);
                const int expected_center = MulDiv(static_cast<int>(std::lround(
                    (frame.y - scroll + frame.height / 2.0) * 96.0)),
                    static_cast<int>(page_dpi), 96 * 96);
                const int actual_center = (edit_bounds.top + edit_bounds.bottom) / 2;
                expect(std::abs(actual_center - expected_center) <= 1, message);
            };
            validate_edit_center(slot_name, wheel_layout.slot_name,
                "custom-name edit content is vertically centered in its forty-DIP frame");
            HWND browser_url = child_with_id(window, 2037);
            validate_edit_center(browser_url, wheel_layout.browser_url,
                "browser URL edit content is vertically centered in its forty-DIP frame");
            SetFocus(slot_mode);
            const int frame_x = MulDiv(static_cast<int>(std::lround(
                (wheel_layout.slot_name.x + 5.0) * 96.0)), static_cast<int>(page_dpi), 96 * 96);
            const int frame_y = MulDiv(static_cast<int>(std::lround(
                (wheel_layout.slot_name.y - scroll + 2.0) * 96.0)), static_cast<int>(page_dpi), 96 * 96);
            SendMessageW(wheel_page, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(frame_x, frame_y));
            pump();
            expect(GetFocus() == slot_name, "clicking the edit-frame padding focuses the real edit control");

            SendMessageW(slot_mode, CB_SETCURSEL, 0, 0);
            SendMessageW(GetParent(slot_mode), WM_COMMAND,
                MAKEWPARAM(2033, CBN_SELCHANGE), reinterpret_cast<LPARAM>(slot_mode));
            pump();
        }
        if (slot_name) SetWindowTextW(slot_name, L"应放弃的草稿");
        SendMessageW(window, WM_CLOSE, 0, 0); pump();
        expect(!IsWindowVisible(window) && !saved, "close hides without saving");
        settings.show(model);
        validate_visible_control_pixels();
        pump();
        expect(SendMessageW(clean_spreadsheet_text, BM_GETCHECK, 0, 0) == BST_UNCHECKED,
            "reopening discards an unsaved spreadsheet text cleaning change");
        expect(SendMessageW(clean_line_breaks, BM_GETCHECK, 0, 0) == BST_UNCHECKED
            && !IsWindowEnabled(clean_line_breaks), "重新打开设置会丢弃未保存的换行清洗草稿");
        SendMessageW(clean_spreadsheet_text, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(clean_line_breaks, BM_SETCHECK, BST_CHECKED, 0);
        wchar_t restored_name[128]{};
        if (slot_name) GetWindowTextW(slot_name, restored_name, static_cast<int>(std::size(restored_name)));
        expect(std::wstring(restored_name) == model.wheel.extended_wheel.slots[0].name,
            "reopening discards an unsaved slot draft");
        HWND slot_action = child_with_id(window, 2035);
        HWND slot_value = child_with_id(window, 2038);
        if (slot_action && slot_value) {
            SendMessageW(GetParent(slot_action), WM_COMMAND,
                MAKEWPARAM(2035, BN_CLICKED), reinterpret_cast<LPARAM>(slot_action));
            constexpr UINT captured_key = WM_APP + 41; // 录制钩子向设置窗口投递物理按键。
            // 钩子已截断按键，但失活通知可能先于队列中的按键投递。
            PostMessageW(window, captured_key, VK_RWIN, 0);
            SendMessageW(window, WM_ACTIVATE, WA_INACTIVE, 0);
            pump();
            SendMessageW(window, WM_ACTIVATE, WA_ACTIVE, 0);
            SendMessageW(window, WM_KEYDOWN, VK_ESCAPE, 0);
            wchar_t win_text[128]{};
            GetWindowTextW(slot_value, win_text, static_cast<int>(std::size(win_text)));
            expect(std::wstring(win_text) == L"Win", "right Win records alone while Escape stays reserved");
            settings.cancel_input_for_reset();
            wchar_t reset_action[64]{};
            GetWindowTextW(slot_action, reset_action, static_cast<int>(std::size(reset_action)));
            expect(std::wstring(reset_action) == L"录制", "emergency cleanup stops recording without committing the draft");
            SendMessageW(GetParent(slot_action), WM_COMMAND,
                MAKEWPARAM(2035, BN_CLICKED), reinterpret_cast<LPARAM>(slot_action));
            SendMessageW(window, WM_KEYDOWN, VK_PROCESSKEY, 0);
            SendMessageW(window, WM_KEYDOWN, VK_PACKET, 0);
            wchar_t placeholder_text[128]{};
            GetWindowTextW(slot_value, placeholder_text, static_cast<int>(std::size(placeholder_text)));
            expect(std::wstring(placeholder_text).find(L"Process") == std::wstring::npos,
                "IME placeholder keys never appear in the live shortcut display");
            SendMessageW(window, captured_key, VK_LWIN, 0);
            SendMessageW(window, WM_ACTIVATE, WA_INACTIVE, 0);
            SendMessageW(window, WM_ACTIVATE, WA_ACTIVE, 0);
            SendMessageW(window, WM_KEYDOWN, VK_LCONTROL, 0);
            SendMessageW(window, WM_KEYUP, VK_LCONTROL, 0);
            SendMessageW(window, WM_KEYDOWN, VK_LSHIFT, 0);
            SendMessageW(window, WM_KEYUP, VK_LSHIFT, 0);
            SendMessageW(window, WM_KEYDOWN, VK_F12, 0);
            SendMessageW(window, WM_KEYUP, VK_F12, 0);
            wchar_t live_hotkey[128]{};
            GetWindowTextW(slot_value, live_hotkey, static_cast<int>(std::size(live_hotkey)));
            expect(std::wstring(live_hotkey) == L"Ctrl+Shift+Win+F12",
                "settings recorder accumulates keys across separate press/release cycles");
            SendMessageW(GetParent(slot_action), WM_COMMAND,
                MAKEWPARAM(2035, BN_CLICKED), reinterpret_cast<LPARAM>(slot_action));
            expect(client_corners_avoid_system_white(slot_action),
                "recording-state text changes remain on one dark owner-drawn surface");
        }
        HWND radius = child_with_id(window, 2013);
        if (radius) SendMessageW(radius, TBM_SETPOS, TRUE, 250);
        if (preview_found && slot_name) {
            HWND preview = nullptr;
            EnumChildWindows(window, [](HWND child, LPARAM context) -> BOOL {
                wchar_t name[128]{}; GetClassNameW(child, name, static_cast<int>(std::size(name)));
                if (wcscmp(name, L"SuperMiddleKeySettingsPreview") == 0) { *reinterpret_cast<HWND*>(context) = child; return FALSE; }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&preview));
            RECT preview_rect{}; GetClientRect(preview, &preview_rect);
            const double center_x = preview_rect.right / 2.0, center_y = preview_rect.bottom / 2.0;
            const double selection_radius = std::min(preview_rect.right, preview_rect.bottom) * 0.39;
            for (int index = 0; index < 12; ++index) {
                const auto geometry = smk::core::extended_slot_geometry(index, 0.0);
                const double angle = ((geometry.start_degrees + geometry.end_degrees) * 0.5)
                    * 3.14159265358979323846 / 180.0;
                const int x = static_cast<int>(std::lround(center_x + selection_radius * std::cos(angle)));
                const int y = static_cast<int>(std::lround(center_y + selection_radius * std::sin(angle)));
                SendMessageW(preview, WM_LBUTTONDOWN, 0, MAKELPARAM(x, y)); pump();
                const auto name = L"槽位草稿 " + std::to_wstring(index + 1);
                SetWindowTextW(slot_name, name.c_str()); pump();
            }
        }
        SendMessageW(GetParent(eight_sectors), WM_COMMAND,
            MAKEWPARAM(2011, BN_CLICKED), reinterpret_cast<LPARAM>(eight_sectors));
        const HWND capture_images = child_with_id(window, 2017);
        Button_SetCheck(quick_copy, BST_CHECKED);
        Button_SetCheck(capture_images, BST_CHECKED);
        auto quick_settings = model;
        quick_settings.wheel.quick_copy = false;
        settings.synchronize_quick_settings(model, quick_settings);
        expect(Button_GetCheck(quick_copy) == BST_UNCHECKED && Button_GetCheck(capture_images) == BST_CHECKED,
            "设置轮盘仅改快捷复制时保留窗口未保存的捕图草稿");
        Button_SetCheck(clean_spreadsheet_text, BST_UNCHECKED);
        auto cleaning_settings = quick_settings;
        cleaning_settings.clipboard.clean_spreadsheet_plain_text = true;
        cleaning_settings.clipboard.clean_spreadsheet_line_breaks = true;
        settings.synchronize_quick_settings(quick_settings, cleaning_settings);
        expect(Button_GetCheck(clean_spreadsheet_text) == BST_CHECKED && Button_GetCheck(clean_line_breaks) == BST_CHECKED
            && IsWindowEnabled(clean_line_breaks), "清洗设置提交时同步父子开关和可用状态");
        SendMessageW(window, WM_COMMAND, MAKEWPARAM(2001, BN_CLICKED), 0); pump();
        expect(saved && !IsWindowVisible(window), "save applies the draft and closes");
        expect(saved_settings.wheel.radius == 250, "save applies the current radius slider value");
        expect(saved_settings.wheel.sector_count == 8, "设置轮盘同步保留未保存的八扇区选择");
        expect(!saved_settings.wheel.quick_copy && saved_settings.clipboard.capture_images,
            "窗口保存同时保留已提交的快捷复制值和未保存的捕图草稿");
        expect(saved_settings.clipboard.clean_spreadsheet_plain_text,
            "save persists the spreadsheet text cleaning switch");
        expect(saved_settings.clipboard.clean_spreadsheet_line_breaks, "保存时同时持久化换行清洗子选项");
        expect(saved_settings.wheel.extended_wheel.slots[0].hotkey == L"Ctrl+Shift+Win+F12",
            "ending a persistent recording commits the chord to the selected slot");
        for (int index = 0; index < smk::core::kExtendedSlotCount; ++index)
            expect(saved_settings.wheel.extended_wheel.slots[static_cast<std::size_t>(index)].name == L"槽位草稿 " + std::to_wstring(index + 1),
                "all twelve extended slot drafts survive switching and save");

        const auto persisted = saved_settings;
        allow_save = false;
        settings.show(persisted); pump();
        wchar_t reopened_hotkey[128]{};
        GetWindowTextW(slot_value, reopened_hotkey, static_cast<int>(std::size(reopened_hotkey)));
        expect(std::wstring(reopened_hotkey) == L"Ctrl+Shift+Win+F12",
            "切回窗口后继续录入的徽标键组合保存并重开后仍完整");
        expect(IsWindowEnabled(clean_line_breaks)
            && SendMessageW(clean_line_breaks, BM_GETCHECK, 0, 0) == BST_CHECKED,
            "重新打开已保存配置时恢复父子清洗开关");
        expect(Button_GetCheck(eight_sectors) == BST_CHECKED, "重新打开时恢复八扇区选择");
        cleaning_settings = persisted;
        cleaning_settings.clipboard.clean_spreadsheet_plain_text = false;
        cleaning_settings.clipboard.clean_spreadsheet_line_breaks = false;
        settings.synchronize_quick_settings(persisted, cleaning_settings);
        Button_SetCheck(clean_spreadsheet_text, BST_CHECKED);
        Button_SetCheck(clean_line_breaks, BST_CHECKED);
        HWND administrator = child_with_id(window, 2019);
        const auto previous_admin = SendMessageW(administrator, BM_GETCHECK, 0, 0);
        SendMessageW(GetParent(administrator), WM_COMMAND,
            MAKEWPARAM(2019, BN_CLICKED), reinterpret_cast<LPARAM>(administrator));
        SendMessageW(window, WM_COMMAND, MAKEWPARAM(2001, BN_CLICKED), 0); pump();
        expect(IsWindowVisible(window)
            && SendMessageW(administrator, BM_GETCHECK, 0, 0) == previous_admin,
            "failed privilege-mode save keeps the window open and restores the prior switch");
        expect(Button_GetCheck(clean_spreadsheet_text) == BST_UNCHECKED
            && Button_GetCheck(clean_line_breaks) == BST_UNCHECKED && !IsWindowEnabled(clean_line_breaks),
            "窗口保存失败时恢复到设置轮盘最后提交的清洗开关值");
        SendMessageW(window, WM_CLOSE, 0, 0); pump();
        // 额外走一次真实的顶层窗口激活切换，并直接用“保存”提交录制。
        allow_save = true;
        settings.show(model); pump();
        SendMessageW(GetParent(slot_action), WM_COMMAND,
            MAKEWPARAM(2035, BN_CLICKED), reinterpret_cast<LPARAM>(slot_action));
        SendMessageW(window, WM_KEYDOWN, VK_LWIN, 0);
        SendMessageW(window, WM_KEYUP, VK_LWIN, 0);
        HWND other = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP,
            0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (other) {
            ShowWindow(other, SW_SHOW);
            SetActiveWindow(other); pump();
            expect(GetActiveWindow() == other, "测试辅助窗口取得激活状态");
            SetActiveWindow(window); pump();
            DestroyWindow(other);
        } else expect(false, "创建切换焦点的辅助窗口");
        SendMessageW(window, WM_KEYDOWN, 'E', 0);
        SendMessageW(window, WM_KEYUP, 'E', 0);
        SendMessageW(window, WM_COMMAND, MAKEWPARAM(2001, BN_CLICKED), 0); pump();
        expect(!IsWindowVisible(window) && saved_settings.wheel.extended_wheel.slots[0].enabled
            && saved_settings.wheel.extended_wheel.slots[0].hotkey == L"Win+E",
            "徽标键录入后窗口实际失焦并切回，继续按 E 后直接保存完整组合");
        settings.detach_update_controller();
        expect(!update_controller.has_observer(),
            "settings window synchronously detaches its updater observer before teardown");
        update_controller.emit({});
    }
    OleUninitialize();
    if (!failures) std::cout << "Native settings window tests passed.\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
