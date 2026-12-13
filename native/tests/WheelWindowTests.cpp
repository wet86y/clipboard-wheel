#include "core/WheelInteraction.h"
#include "platform/windows/DiagnosticLog.h"
#include "platform/windows/ShortcutIconResolver.h"
#include "ui/WheelWindow.h"

#include <windows.h>
#include <ole2.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>

namespace {
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}
void pump_for(DWORD milliseconds) {
    const ULONGLONG end = GetTickCount64() + milliseconds;
    while (GetTickCount64() < end) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        Sleep(1);
    }
}
int environment_integer(const wchar_t* name, int fallback) {
    wchar_t* value = nullptr;
    std::size_t length = 0;
    if (_wdupenv_s(&value, &length, name) != 0 || !value) return fallback;
    const int result = _wtoi(value); free(value); return result;
}
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // 可选独立桌面，仅用于无前台干扰的连续帧基准和资源回归。
    HDESK isolated = nullptr;
    const auto original = GetThreadDesktop(GetCurrentThreadId());
    if (environment_integer(L"SMK_WHEEL_TEST_ISOLATED", 0)) {
        const auto desktop = L"SuperMiddleKeyWheelTest" + std::to_wstring(GetCurrentProcessId());
        isolated = CreateDesktopW(desktop.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!isolated || !SetThreadDesktop(isolated)) return EXIT_FAILURE;
    }
    if (FAILED(OleInitialize(nullptr))) return EXIT_FAILURE;
    smk::windows::diagnostic_initialize();
    wchar_t executable[32768]{};
    GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));
    wchar_t temporary[MAX_PATH]{};
    GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary);
    const std::wstring shortcut_path = std::wstring(temporary) + L"smk-wheel-icon-"
        + std::to_wstring(GetCurrentProcessId()) + L".lnk";
    Microsoft::WRL::ComPtr<IShellLinkW> shortcut;
    Microsoft::WRL::ComPtr<IPersistFile> shortcut_file;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(shortcut.GetAddressOf()))) && SUCCEEDED(shortcut.As(&shortcut_file))) {
        shortcut->SetPath(executable);
        shortcut->SetIconLocation(executable, 0);
        expect(SUCCEEDED(shortcut_file->Save(shortcut_path.c_str(), TRUE)),
            "wheel shortcut icon fixture is saved");
    }
    if (std::filesystem::exists(shortcut_path)) {
        HICON resolved_icon = smk::windows::resolve_shortcut_icon(shortcut_path, 40);
        expect(resolved_icon != nullptr, "wheel shortcut icon fixture resolves to an HICON");
        if (resolved_icon) DestroyIcon(resolved_icon);
    }
    {
        const int hold = environment_integer(L"SMK_WHEEL_TEST_HOLD_MS", 0);
        if (hold > 0 && GetConsoleWindow()) ShowWindow(GetConsoleWindow(), SW_HIDE);
        smk::ui::WheelWindow wheel;
        expect(wheel.create(GetModuleHandleW(nullptr)), "wheel window creates");
        smk::core::AppSettings settings;
        settings.wheel.radius = 120;
        settings.wheel.inner_dead_zone_radius = 30;
        settings.wheel.sector_count = environment_integer(L"SMK_WHEEL_TEST_SECTORS", 6);
        settings.wheel.shape = L"circle";
        settings.wheel.quick_copy = true;
        smk::core::ClipboardEntry entry;
        entry.id = L"text";
        entry.display_text = L"A long clipboard preview with multiple lines and 中文内容";
        entry.plain_text = L"A long clipboard preview\r\nwith\ttabs and 中文内容 that must be clipped safely";
        smk::core::ClipboardEntry image_entry;
        image_entry.id = L"image";
        image_entry.is_image_content = true;
        image_entry.plain_text = L"browser fallback text";
        image_entry.html_text = L"<img src=\"browser-image\">";
        image_entry.image_width = image_entry.image_height = 1;
        image_entry.image_png_bytes = std::make_shared<const std::vector<std::uint8_t>>(std::vector<std::uint8_t>{
            137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,1,0,0,0,1,8,4,0,0,0,
            181,28,12,2,0,0,0,11,73,68,65,84,120,218,99,252,255,31,0,2,235,1,245,143,89,
            148,187,0,0,0,0,73,69,78,68,174,66,96,130,
        });
        image_entry.preview_image_png_bytes = image_entry.image_png_bytes;
        auto missing_preview = image_entry;
        missing_preview.id = L"image-without-preview";
        missing_preview.preview_image_png_bytes.reset();
        const auto slots = smk::core::build_wheel_slots(
            {entry, image_entry, missing_preview}, settings.wheel.sector_count, true);
        POINT center{320, 320};
        (void)wheel.show(center, slots, settings);
        expect(wheel.cached_text_line_count_for_testing() >= 2,
            "managed-style preview text is pre-wrapped into cached lines");
        expect(wheel.multiline_text_layout_count_for_testing() == 0,
            "pre-wrapped preview lines cannot wrap again and overlap near the sector edge");
        expect(wheel.cached_image_preview_count_for_testing() == 1,
            "wheel decodes only explicit low-resolution previews and never falls back to the original image");
        expect(wheel.nontransparent_slot_count_for_testing() == slots.size(), "initial DIB frame contains every wheel sector");
        pump_for(16);
        expect(wheel.nontransparent_slot_count_for_testing() == slots.size(), "16ms DIB frame contains every wheel sector");
        pump_for(42);
        expect(wheel.nontransparent_slot_count_for_testing() == slots.size(), "58ms animation milestone contains every wheel sector");
        pump_for(22);
        HWND window = FindWindowW(L"SuperMiddleKeyNativeWheel", nullptr);
        expect(window && IsWindowVisible(window), "layered wheel becomes visible");
        expect(window && (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYERED), "wheel uses a layered window");
        if (hold > 0) {
            // 设置轮盘预览入口：仅测试进程使用，不更改用户配置或历史。
            if (environment_integer(L"SMK_WHEEL_TEST_QUICK_SETTINGS", 0)) {
                auto preview_settings = settings;
                preview_settings.wheel.radius = environment_integer(L"SMK_WHEEL_TEST_RADIUS", 180);
                preview_settings.wheel.inner_dead_zone_radius = environment_integer(L"SMK_WHEEL_TEST_DEAD_ZONE", 42);
                smk::core::normalize_settings(preview_settings);
                expect(wheel.show(center, slots, preview_settings), "预览尺寸与普通剪贴板测试样本隔离");
                pump_for(80);
                smk::core::QuickSettingsDraft preview(preview_settings);
                preview.toggle(smk::core::QuickSetting::clean_line_breaks);
                if (environment_integer(L"SMK_WHEEL_TEST_QUICK_PENDING", 0))
                    preview.toggle(smk::core::QuickSetting::clear_history);
                expect(wheel.show_quick_settings(preview), "设置轮盘预览成功显示");
                const int selected = environment_integer(L"SMK_WHEEL_TEST_QUICK_SELECTED", -1);
                if (selected >= 0 && selected < 5) {
                    const double angle = (-90.0 + (selected + 0.5) * 72.0) * 3.14159265358979323846 / 180.0;
                    const double scale = GetDpiForWindow(window) / 96.0;
                    const double radius = (preview_settings.wheel.radius + preview_settings.wheel.inner_dead_zone_radius) * 0.5;
                    wheel.update_pointer(POINT{center.x + static_cast<LONG>(std::lround(std::cos(angle) * radius * scale)),
                        center.y + static_cast<LONG>(std::lround(std::sin(angle) * radius * scale))});
                }
                for (int index = 0; index < 5; ++index)
                    std::cout << "quick_detail_" << index << '=' << wheel.quick_setting_detail_level_for_testing(index) << '\n';
            }
            std::cout << "wheel_hwnd=" << reinterpret_cast<std::uintptr_t>(window) << '\n' << std::flush;
            pump_for(static_cast<DWORD>(hold));
            expect(wheel.show(center, slots, settings), "预览后恢复普通轮盘测试尺寸");
            pump_for(80);
        }
        wheel.update_pointer(POINT{320, 220});
        expect(wheel.selected_index() == 0, "physical point above center selects sector zero");
        expect(wheel.refresh_selected_lock(true), "selected clipboard sector accepts an immediate lock refresh");
        expect(wheel.selected_entry() && wheel.selected_entry()->is_locked,
            "lock refresh updates the visible wheel slot copy");
        wheel.update_pointer(POINT{320, -200});
        expect(wheel.selected_index() == 0, "普通轮盘保留超出外缘仍按方向选择的行为");
        wheel.update_pointer(center);
        expect(wheel.selected_index() == -1, "center dead zone cancels selection");
        wheel.hide();
        pump_for(20);
        (void)wheel.show(center, slots, settings);
        pump_for(80);
        expect(IsWindowVisible(window), "reopening during hide cancels the stale hide animation");
        wheel.hide();
        pump_for(140);
        expect(!IsWindowVisible(window), "hide animation completes at 60ms");

        settings.wheel.shape = L"circle";
        settings.wheel.radius = 180;
        settings.wheel.extended_wheel.enabled = true;
        settings.wheel.extended_wheel.breakout_buffer_pixels = 18;
        smk::core::initialize_slot_indices(settings);
        for (int index = 0; index < smk::core::kExtendedSlotCount; ++index) {
            auto& action = settings.wheel.extended_wheel.slots[static_cast<std::size_t>(index)];
            action.enabled = true; action.mode = L"hotkey";
            action.hotkey = L"Ctrl+" + std::to_wstring(index);
            action.name = L"Extended action with a marquee " + std::to_wstring(index);
        }
        if (std::filesystem::exists(shortcut_path)) {
            auto& icon_action = settings.wheel.extended_wheel.slots[1];
            icon_action.mode = L"shortcut";
            icon_action.shortcut_path = shortcut_path;
            icon_action.name.clear();
        }
        settings.wheel.extended_wheel.slots[2].name = L"MicrosoftEdge";
        settings.wheel.extended_wheel.slots[3].name = L"Edge";
        (void)wheel.show(center, slots, settings);
        pump_for(80);
        if (std::filesystem::exists(shortcut_path)) {
            // 异步外壳首次加载可能晚于显示动画结束，单独等待结果，不延长动画断言。
            const auto deadline = GetTickCount64() + 3000;
            while (!wheel.cached_extended_icon_count_for_testing() && GetTickCount64() < deadline) pump_for(10);
            const auto icon_count = wheel.cached_extended_icon_count_for_testing();
            if (icon_count != 1) std::cerr << "extended_icon_count=" << icon_count << '\n';
            expect(icon_count == 1,
                "runtime extended wheel resolves and caches the configured shortcut icon");
            expect(wheel.extended_slot_has_marquee_for_testing(1),
                "shortcut filename fallback uses the same measured marquee path as a custom name");
        }
        expect(wheel.extended_slot_has_marquee_for_testing(2),
            "an Edge-length name scrolls as soon as DirectWrite reports visible truncation");
        expect(!wheel.extended_slot_has_marquee_for_testing(3),
            "a short name that fits the runtime viewport does not start a marquee");
        const double wheel_dpi_scale = GetDpiForWindow(window) / 96.0;
        const LONG breakout_offset = static_cast<LONG>(std::lround(
            (settings.wheel.radius + settings.wheel.extended_wheel.breakout_buffer_pixels + 30.0)
            * wheel_dpi_scale));
        const LONG latched_offset = static_cast<LONG>(std::lround(
            (settings.wheel.radius + settings.wheel.extended_wheel.breakout_buffer_pixels / 2.0)
            * wheel_dpi_scale));
        wheel.update_pointer(POINT{center.x, center.y - breakout_offset});
        expect(wheel.active_extended_direction() == smk::core::ExtendedDirection::up,
            "pointer beyond the breakout buffer activates the upper action group");
        expect(wheel.selected_extended_slot() == 1, "top direction selects the middle upper action");
        expect(wheel.visible_extended_slot_count_for_testing() == 0,
            "extended direction animation starts from a transparent zero-millisecond frame");
        pump_for(25);
        expect(wheel.visible_extended_slot_count_for_testing() == 3,
            "all three active-direction slots are present at the 25ms animation midpoint");
        pump_for(30);
        expect(wheel.visible_extended_slot_count_for_testing() == 3,
            "only the active direction's three extended slots remain visible after 50ms");
        const auto extended_selection = wheel.selection();
        expect(std::holds_alternative<smk::core::ExtendedWheelActionSlot>(extended_selection)
            && std::get<smk::core::ExtendedWheelActionSlot>(extended_selection).slot_index == 1,
            "wheel selection returns a discriminated extended action");
        pump_for(420);
        const auto marquee_frames = wheel.rendered_frame_count_for_testing();
        pump_for(80);
        expect(wheel.rendered_frame_count_for_testing() > marquee_frames,
            "selected overflowing shortcut text keeps the frame clock alive after the 350ms lead-in");
        wheel.update_pointer(POINT{center.x + breakout_offset, center.y});
        // The animation ends at 50ms; allow one 60 FPS scheduling quantum so
        // this window-message smoke test is not coupled to the final timer tick.
        pump_for(70);
        expect(wheel.active_extended_direction() == smk::core::ExtendedDirection::right
            && wheel.selected_extended_slot() == 4
            && wheel.visible_extended_slot_count_for_testing() == 3,
            "rapid direction changes cancel the old group and expose only the new three slots");
        wheel.update_pointer(POINT{center.x + latched_offset, center.y});
        expect(wheel.active_extended_direction() == smk::core::ExtendedDirection::right,
            "the breakout buffer keeps the active direction latched while the pointer folds back");
        wheel.update_pointer(POINT{320, 250});
        pump_for(55);
        expect(wheel.active_extended_direction() == smk::core::ExtendedDirection::none,
            "returning inside the main radius hides the extended ring");

        RECT original_bounds{};
        GetWindowRect(window, &original_bounds);
        smk::core::QuickSettingsDraft draft(settings);
        expect(wheel.show_quick_settings(draft), "中心入口可以原位切换到设置轮盘");
        expect(wheel.is_quick_settings() && wheel.quick_setting_count_for_testing() == 5,
            "设置轮盘按四个开关和一个动作建立五个扇区");
        expect(wheel.nontransparent_slot_count_for_testing() == 5, "设置轮盘五个扇区全部绘制");
        RECT quick_bounds{};
        GetWindowRect(window, &quick_bounds);
        expect(EqualRect(&original_bounds, &quick_bounds), "进入设置轮盘保持原中心与窗口尺寸");
        int detailed_count = 0;
        for (int index = 0; index < 5; ++index) {
            const double radians = (-90.0 + (index + 0.5) * 72.0) * 3.14159265358979323846 / 180.0;
            const POINT setting_point{center.x + static_cast<LONG>(std::lround(std::cos(radians) * 100.0 * wheel_dpi_scale)),
                center.y + static_cast<LONG>(std::lround(std::sin(radians) * 100.0 * wheel_dpi_scale))};
            wheel.update_pointer(setting_point);
            expect(wheel.selected_index() == index && wheel.selected_quick_setting().has_value(),
                "设置轮盘用五等分命中，不归入主轮盘六区档位");
            expect(wheel.precise_quick_setting_at(setting_point) == draft.items()[static_cast<std::size_t>(index)].setting,
                "右键精确命中当前点对应的实际设置扇区");
            if (wheel.quick_setting_detail_level_for_testing(index) == 3) ++detailed_count;
        }
        expect(detailed_count > 0, "空间充足的设置扇区显示图标名称和状态");
        expect(!wheel.selected_entry() && std::holds_alternative<std::monostate>(wheel.selection()),
            "设置扇区不会泄漏为剪贴板粘贴或突破动作");
        expect(!wheel.refresh_selected_lock(true), "设置扇区颜色不修改剪贴板锁定状态");
        expect(!wheel.precise_quick_setting_at(POINT{center.x, center.y - static_cast<LONG>(100.0 * wheel_dpi_scale)}),
            "右键位于扇区视觉间隙时不误切换悬停选择的开关");
        draft.toggle(smk::core::QuickSetting::clean_line_breaks);
        draft.toggle(smk::core::QuickSetting::clear_history);
        expect(wheel.refresh_quick_settings(draft), "开关草稿可原位刷新");
        expect(wheel.quick_setting_enabled_for_testing(2) && wheel.quick_setting_enabled_for_testing(3)
            && wheel.quick_setting_enabled_for_testing(4), "父子清洗及待清空状态同步显示");
        wheel.update_pointer(POINT{center.x, center.y - breakout_offset});
        pump_for(80);
        expect(wheel.selected_index() == -1 && wheel.selected_extended_slot() == -1
            && wheel.visible_extended_slot_count_for_testing() == 0,
            "设置轮盘超出可见外缘不选择设置也不展开突破轮盘");
        expect(wheel.is_center_point(center), "中心右键入口按真实坐标识别");
        expect(wheel.show_clipboard_slots(slots, settings) && !wheel.is_quick_settings(),
            "退出设置轮盘可原位刷新普通轮盘");
        GetWindowRect(window, &quick_bounds);
        expect(EqualRect(&original_bounds, &quick_bounds), "返回普通轮盘同样保持窗口尺寸");

        settings.wheel.radius = 80;
        settings.wheel.inner_dead_zone_radius = 0;
        settings.wheel.extended_wheel.enabled = false;
        (void)wheel.show(center, slots, settings);
        pump_for(80);
        expect(wheel.show_quick_settings(draft), "最小轮盘尺寸能够显示设置轮盘");
        expect(wheel.is_center_point(center), "零死区配置仍保留可点击的中心入口");
        int reduced_count = 0;
        for (int index = 0; index < 5; ++index)
            if (wheel.quick_setting_detail_level_for_testing(index) < 3) ++reduced_count;
        expect(reduced_count > 0 && wheel.nontransparent_slot_count_for_testing() == 5,
            "最小轮盘按实际空间降级而保持全部扇区可见");
        settings.wheel.inner_dead_zone_radius = 60;
        (void)wheel.show(center, slots, settings);
        expect(wheel.show_quick_settings(draft), "极窄圆环的内容裁剪和布局安全");
        int compact_marquee_count = 0;
        for (int index = 0; index < 5; ++index) {
            expect(wheel.quick_setting_detail_level_for_testing(index) >= 1
                && wheel.quick_setting_has_name_for_testing(index),
                "最小半径与最大死区组合下五项均保留可见名称");
            expect(wheel.quick_setting_name_width_for_testing(index) >= 30.0,
                "极窄圆环沿切线排版后每项至少具有三个汉字的可读窗口宽度");
            if (wheel.quick_setting_has_marquee_for_testing(index)) ++compact_marquee_count;
        }
        expect(compact_marquee_count > 0, "极窄圆环中溢出的名称仍循环滚动，避免固定裁切内容");
        wheel.hide();
        pump_for(80);

        // 不处理消息时，时钟只能有一个待消费通知，切换代次后原通知必须失效。
        settings.wheel.radius = 120;
        settings.wheel.inner_dead_zone_radius = 30;
        expect(wheel.show(center, slots, settings), "动画测试轮盘可显示");
        expect(wheel.first_visible_ms_for_testing() < 0, "初始全透明帧不计入首次可见");
        Sleep(85);
        MSG tick{};
        unsigned int queued = 0;
        while (PeekMessageW(&tick, window, WM_APP + 73, WM_APP + 73, PM_REMOVE)) ++queued;
        if (environment_integer(L"SMK_WHEEL_TEST_BENCHMARK", 0))
            std::cout << "85 毫秒积压通知=" << queued << '\n';
        expect(queued <= 1, "界面繁忙时主轮盘动画消息不会积压");
        expect(wheel.show(center, slots, settings), "重复开启能够创建新时钟");
        const auto old_frames = wheel.rendered_frame_count_for_testing();
        if (queued) DispatchMessageW(&tick);
        expect(old_frames == wheel.rendered_frame_count_for_testing(), "过期动画消息不会绘制新会话");
        pump_for(110);
        expect(wheel.first_visible_ms_for_testing() >= 0.0 && wheel.layout_hits_for_testing() > 0,
            "首个非透明帧可测量且重复打开复用排版");
        wheel.hide_immediately();
        wheel.release_unused_cache();
        expect(wheel.cached_image_preview_count_for_testing() == 0 && wheel.cached_text_line_count_for_testing() == 0,
            "历史超预算可释放轮盘预览及排版资源");

        wheel.force_timer_failure_for_testing(true);
        expect(wheel.show(center, slots, settings) && wheel.first_visible_ms_for_testing() >= 0.0,
            "两种计时器均不可用时立即提交非透明帧");
        wheel.update_pointer({center.x + 65, center.y - 65});
        expect(wheel.rendered_frame_count_for_testing() >= 3, "无时钟时选中效果立即生效");
        wheel.hide();
        expect(!IsWindowVisible(window) && !wheel.visible(), "无时钟时立即隐藏窗口");
        wheel.force_timer_failure_for_testing(false);
        wheel.force_surface_failure_for_testing(true);
        expect(!wheel.show(center, slots, settings) && !wheel.visible() && !IsWindowVisible(window),
            "持续设备丢失时同步重建有上限，并取消不可见轮盘");
        wheel.force_surface_failure_for_testing(false);
        expect(wheel.show(center, slots, settings), "设备恢复后能够重新显示");
        wheel.hide_immediately();

        // 设置窗口只提供外观，检查实际显示范围、死区判定和透明度在轮盘模式切换中一致。
        auto committed = settings;
        committed.wheel.animation_enabled = false;
        const POINT probe{center.x, center.y + static_cast<LONG>(50.0*wheel_dpi_scale)};
        const smk::core::WheelAppearance appearance{176,70,.52};
        expect(wheel.show(center,slots,committed,appearance) && wheel.is_center_point(probe) &&
            wheel.opacity_for_testing() == .52, "中键唤起使用当前死区与透明度草稿");
        RECT preview_bounds{}, saved_bounds{};
        GetWindowRect(window,&preview_bounds);
        expect(wheel.show_quick_settings(draft) && wheel.show_clipboard_slots(slots,committed)
            && wheel.is_center_point(probe) && wheel.opacity_for_testing() == .52,
            "同次中键会话切换模式时保留预览");
        wheel.hide_immediately();
        expect(wheel.show(center,slots,committed) && !wheel.is_center_point(probe)
            && wheel.opacity_for_testing() == committed.wheel.opacity, "无预览的下次会话恢复保存的配置");
        GetWindowRect(window,&saved_bounds);
        expect(preview_bounds.right-preview_bounds.left > saved_bounds.right-saved_bounds.left,
            "临时半径改变实际轮盘窗口大小");
        wheel.hide_immediately();

        // 基准开关只在测试程序内生效，不把机器相关耗时作为功能断言。
        const auto cycles = environment_integer(L"SMK_WHEEL_TEST_BENCHMARK", 0);
        if (cycles > 0) {
            std::vector<double> visible_times;
            for (int i = 0; i < cycles; ++i) {
                if (!wheel.show(center, slots, settings)) break;
                const auto until = GetTickCount64() + 1000;
                while (wheel.first_visible_ms_for_testing() < 0 && GetTickCount64() < until) pump_for(1);
                if (wheel.first_visible_ms_for_testing() >= 0)
                    visible_times.push_back(wheel.first_visible_ms_for_testing());
                wheel.hide_immediately();
            }
            expect(visible_times.size() == static_cast<std::size_t>(cycles), "每次基准唤起都有实际可见帧");
            if (!visible_times.empty()) {
                std::sort(visible_times.begin(), visible_times.end());
                std::cout << "首个可见帧样本=" << visible_times.size()
                    << " 中位毫秒=" << visible_times[visible_times.size() / 2]
                    << " 第95百分位毫秒=" << visible_times[(visible_times.size() * 95 - 1) / 100]
                    << " 最大毫秒=" << visible_times.back()
                    << " 排版复用次数=" << wheel.layout_hits_for_testing() << '\n';
            }
        }

        if (std::filesystem::exists(shortcut_path)) {
            smk::windows::clear_shortcut_icon_cache();
            constexpr UINT icon_ready = WM_APP + 115; // 此测试窗口仅用于接收异步结果。
            const auto initial = smk::windows::request_shortcut_icon(shortcut_path, 48, window, icon_ready, 1);
            expect(!initial, "异步冷查询不会等待文件系统");
            if (initial) DestroyIcon(initial);
            const auto deadline = GetTickCount64() + 3000;
            while (smk::windows::shortcut_icon_cache_stats().pending && GetTickCount64() < deadline) pump_for(10);
            HICON ready = smk::windows::request_shortcut_icon(shortcut_path, 48, window, icon_ready, 1);
            expect(ready != nullptr, "后台解析完成后可直接取得独立图标");
            if (ready) DestroyIcon(ready);
            const auto before = smk::windows::shortcut_icon_cache_stats();
            for (int i = 0; i < 130; ++i) {
                auto icon = smk::windows::resolve_shortcut_icon(shortcut_path, 16 + i);
                if (icon) DestroyIcon(icon);
            }
            const auto stats = smk::windows::shortcut_icon_cache_stats();
            expect(stats.count <= 128 && stats.pixel_bytes <= 16 * 1024 * 1024 && stats.evictions > before.evictions,
                "图标缓存同时遵守数量和像素上限，并淘汰最近最少使用项");
            smk::windows::clear_shortcut_icon_cache();
            expect(smk::windows::shortcut_icon_cache_stats().count == 0, "清理图标缓存后无残留");
        }
    }
    expect(smk::windows::shutdown_shortcut_icons(2000), "图标线程可在有限时间内退出");
    DeleteFileW(shortcut_path.c_str());
    smk::windows::diagnostic_shutdown();
    OleUninitialize();
    if (isolated) { SetThreadDesktop(original); CloseDesktop(isolated); }
    if (!failures) std::cout << "Native wheel window smoke tests passed.\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
