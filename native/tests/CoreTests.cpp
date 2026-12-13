#include "core/Animation.h"
#include "core/ClipboardHistory.h"
#include "core/ExtendedWheel.h"
#include "core/PastePolicy.h"
#include "core/QuickSettingsWheel.h"
#include "core/Settings.h"
#include "core/WheelLayout.h"
#include "core/WheelInteraction.h"
#include "core/WheelVisualGeometry.h"
#include "updater/NativeUpdateCoordinator.h"
#include "updater/UpdatePolicy.h"

#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <numbers>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << message << '\n';
    }
}

smk::core::ClipboardEntry entry(std::wstring id, std::wstring text) {
    smk::core::ClipboardEntry value;
    value.id = std::move(id);
    value.display_text = text;
    value.plain_text = std::move(text);
    return value;
}

void settings_tests() {
    smk::core::AppSettings settings;
    settings.settings_version = 1;
    settings.wheel.shape = L"invalid";
    settings.wheel.sector_count = 7;
    settings.wheel.radius = 999;
    settings.clipboard.max_history_items = 99;
    smk::core::normalize_settings(settings);
    expect(settings.settings_version == 4, "settings version normalizes to v4");
    expect(settings.wheel.shape == L"circle", "unknown wheel shape falls back to circle");
    expect(settings.wheel.sector_count == 6 || settings.wheel.sector_count == 8, "circle sector count snaps to a tier");
    expect(settings.wheel.radius == 360, "wheel radius matches managed normalization range");
    expect(settings.clipboard.max_history_items == 8, "history count remains fixed at eight");
    settings.clipboard.clean_spreadsheet_line_breaks = true;
    smk::core::normalize_settings(settings);
    expect(!settings.clipboard.clean_spreadsheet_line_breaks, "父清洗关闭时，配置归一化会关闭换行清洗");
    settings.clipboard.clean_spreadsheet_plain_text = true;
    settings.clipboard.clean_spreadsheet_line_breaks = true;
    smk::core::normalize_settings(settings);
    expect(settings.clipboard.clean_spreadsheet_line_breaks, "父清洗开启时保留换行清洗选项");
    for (int index = 0; index < smk::core::kExtendedSlotCount; ++index) {
        expect(settings.wheel.extended_wheel.slots[static_cast<std::size_t>(index)].slot_index == index, "slot indexes normalize");
    }
    settings.wheel.shape = L"rectangle";
    settings.wheel.sector_count = 4;
    smk::core::normalize_settings(settings);
    expect(settings.wheel.shape == L"circle" && settings.wheel.sector_count == 6,
        "旧矩形四扇区迁移为圆形六扇区");
    settings.wheel.shape = L"rectangle";
    settings.wheel.sector_count = 8;
    smk::core::normalize_settings(settings);
    expect(settings.wheel.shape == L"circle" && settings.wheel.sector_count == 8,
        "旧矩形八扇区迁移为圆形八扇区");
}

void quick_settings_tests() {
    using smk::core::QuickSetting;
    const smk::core::AppSettings initial;
    smk::core::QuickSettingsDraft draft(initial);
    expect(!draft.has_setting_changes(initial) && !draft.clear_history_pending(),
        "新草稿沿用当前设置，清空历史尚未选择");

    const auto items = draft.items();
    const std::vector<smk::core::QuickSettingItem> expected_items{
        {QuickSetting::quick_copy, L"快捷复制", false, true},
        {QuickSetting::capture_images, L"捕获图片", false, false},
        {QuickSetting::clean_spreadsheet_text, L"表格文本清洗", false, false},
        {QuickSetting::clean_line_breaks, L"换行清洗", false, false},
        {QuickSetting::clear_history, L"清空历史", true, false},
    };
    expect(items.size() == expected_items.size(), "设置轮盘包含四个开关和一个清空动作");
    for (std::size_t index = 0; index < items.size() && index < expected_items.size(); ++index) {
        const auto& item = items[index];
        const auto& expected = expected_items[index];
        expect(item.setting == expected.setting && item.name == expected.name
            && item.is_action == expected.is_action && item.enabled == expected.enabled,
            "设置项按顺序提供名称、动作类型和当前状态");
        const double angle = -std::numbers::pi / 2.0 +
            (static_cast<double>(index) + 0.5) * 2.0 * std::numbers::pi / static_cast<double>(items.size());
        expect(smk::core::hit_test_circle(static_cast<int>(items.size()), 42.0,
            100.0 * std::cos(angle), 100.0 * std::sin(angle)) == static_cast<int>(index),
            "设置轮盘按实际设置项数等分，五个扇区均可命中");
    }

    draft.toggle(QuickSetting::clear_history);
    expect(draft.clear_history_pending() && draft.items().back().enabled
        && !draft.has_setting_changes(initial), "清空历史标记待执行，无需保存设置");
    draft.toggle(QuickSetting::clear_history);
    expect(!draft.clear_history_pending() && !draft.items().back().enabled,
        "再次选择清空历史取消待执行动作");
    draft.toggle(QuickSetting::quick_copy);
    draft.toggle(QuickSetting::quick_copy);
    expect(!draft.has_setting_changes(initial), "再次切换快捷复制恢复原值");

    draft.toggle(QuickSetting::clean_line_breaks);
    auto current = initial;
    draft.apply_to(current);
    expect(current.clipboard.clean_spreadsheet_plain_text && current.clipboard.clean_spreadsheet_line_breaks,
        "开启换行清洗时自动开启表格文本清洗");
    draft.toggle(QuickSetting::clean_spreadsheet_text);
    draft.apply_to(current);
    expect(!current.clipboard.clean_spreadsheet_plain_text && !current.clipboard.clean_spreadsheet_line_breaks,
        "关闭表格文本清洗时自动关闭换行清洗");
    draft.toggle(QuickSetting::clean_spreadsheet_text);
    draft.apply_to(current);
    expect(current.clipboard.clean_spreadsheet_plain_text && !current.clipboard.clean_spreadsheet_line_breaks,
        "重新开启表格文本清洗时保持换行清洗关闭");
    draft.toggle(QuickSetting::clean_line_breaks);
    draft.toggle(QuickSetting::clean_line_breaks);
    draft.apply_to(current);
    expect(current.clipboard.clean_spreadsheet_plain_text && !current.clipboard.clean_spreadsheet_line_breaks,
        "关闭换行清洗时保持表格文本清洗开启");

    draft.toggle(QuickSetting::quick_copy);
    draft.toggle(QuickSetting::capture_images);
    current.wheel.radius = 260.0;
    current.wheel.sector_count = 8;
    current.mouse.middle_button_capture_enabled = false;
    current.update.use_acceleration_nodes = false;
    expect(draft.has_setting_changes(current), "提交前识别四项设置中的实际差异");
    draft.apply_to(current);
    expect(!current.wheel.quick_copy && current.clipboard.capture_images && !draft.has_setting_changes(current),
        "合入草稿后快捷复制和捕获图片更新为所选值");
    expect(current.wheel.radius == 260.0 && current.wheel.sector_count == 8
        && !current.mouse.middle_button_capture_enabled && !current.update.use_acceleration_nodes,
        "合入草稿保留其他配置的最新值");
    expect(initial.wheel.quick_copy && !initial.clipboard.capture_images,
        "草稿右键操作不直接修改原有设置");

    smk::core::QuickSettingsDraft merge_draft(initial);
    auto newer = initial;
    newer.clipboard.capture_images = true;
    newer.clipboard.clean_spreadsheet_plain_text = true;
    newer.clipboard.clean_spreadsheet_line_breaks = true;
    expect(!merge_draft.has_setting_changes(newer), "空草稿不把外部已有更新视为待保存变更");
    merge_draft.toggle(QuickSetting::capture_images);
    merge_draft.toggle(QuickSetting::capture_images);
    merge_draft.toggle(QuickSetting::quick_copy);
    expect(merge_draft.has_setting_changes(newer), "提交前对比合并后的快捷复制状态");
    merge_draft.apply_changes_to(newer);
    expect(!newer.wheel.quick_copy && newer.clipboard.capture_images
        && newer.clipboard.clean_spreadsheet_plain_text && newer.clipboard.clean_spreadsheet_line_breaks,
        "保留其他入口已提交的捕图和清洗设置，包括切换后恢复初值的项目");
    expect(!merge_draft.has_setting_changes(newer), "相同值已经保存时无需重复写盘");

    auto clean_initial = initial;
    clean_initial.clipboard.clean_spreadsheet_plain_text = true;
    clean_initial.clipboard.clean_spreadsheet_line_breaks = true;
    smk::core::QuickSettingsDraft clean_draft(clean_initial);
    clean_draft.toggle(QuickSetting::clean_line_breaks);
    auto clean_newer = initial;
    expect(clean_draft.has_setting_changes(clean_newer), "清洗组的父项差异也需要提交");
    clean_draft.apply_changes_to(clean_newer);
    expect(clean_newer.clipboard.clean_spreadsheet_plain_text && !clean_newer.clipboard.clean_spreadsheet_line_breaks,
        "换行设置发生变化时，表格文本清洗和换行清洗按组保存");
}

void layout_tests() {
    expect(smk::core::normalize_sector_count(L"circle", 5) == 6, "历史轮盘最小档位为六扇区");
    expect(smk::core::normalize_sector_count(L"rectangle", 8) == 8, "旧八扇区数量保持为八");
    expect(smk::core::sector_index_from_point(L"circle", 6, 180, 42, 0, 0) == -1, "圆形死区取消选中");
    expect(smk::core::sector_index_from_point(L"circle", 6, 180, 42, 0, -100) == 0, "圆形上方向映射为首个扇区");
    expect(smk::core::sector_index_from_point(L"circle", 6, 180, 42, 1000, 0) == 1, "圆形历史轮盘在外半径之外保留方向选择");
    expect(smk::core::sector_index_from_point(L"rectangle", 4, 180, 42, -100, -100) == 5,
        "旧矩形四扇区的布局入口按圆形六扇区命中");
    expect(smk::core::rectangle_slot_from_point(100, -100, 180, 42, 4) == 0, "top right maps to first rectangle cell");
    expect(smk::core::rectangle_slot_from_point(-100, -100, 180, 42, 4) == 3, "four-cell rectangle proceeds clockwise");
    expect(smk::core::rectangle_slot_from_point(-180, -180, 180, 42, 4) == 3, "rectangle corners are not clipped by a circular radius");
    expect(smk::core::rectangle_slot_from_point(0, -150, 180, 42, 8) == 0, "eight-cell rectangle starts at top center");
    expect(smk::core::rectangle_slot_from_point(150, 0, 180, 42, 8) == 2, "eight-cell rectangle proceeds clockwise");
    expect(smk::core::hit_test_circle(8, 42, 0, -100) == 0, "eight-sector top starts sector zero");
    expect(smk::core::hit_test_circle(8, 42, 100, 0) == 2, "eight-sector right maps clockwise");
    const double boundary = 100.0 * 0.41421356237;
    expect(smk::core::hit_test_circle(8, 42, boundary, -100, 0) == 0, "hysteresis retains prior sector near boundary");
    expect(smk::core::hit_test_circle(8, 42, 120, -100, 0) == 1, "hysteresis releases after boundary buffer");

    std::vector<smk::core::ClipboardEntry> history{entry(L"a", L"A"), entry(L"b", L"B")};
    const auto slots = smk::core::build_wheel_slots(history, 6, true);
    expect(slots.size() == 6, "wheel slots are padded to configured count");
    expect(slots[0].entry && slots[1].entry, "history occupies leading slots");
    expect(!slots[2].entry && !slots[4].entry, "unused slots remain empty");
    expect(slots[5].entry && slots[5].entry->is_quick_copy, "quick copy always occupies the final slot");

    for (const double scale : {1.0, 1.25, 1.5, 2.0}) {
        smk::core::WheelCoordinateSpace coordinates{ -1920.0, 540.0, scale };
        expect(std::abs(coordinates.logical_dx(-1920.0 + 100.0 * scale) - 100.0) < 0.0001, "DPI coordinate conversion preserves logical X");
        expect(std::abs(coordinates.logical_dy(540.0 - 80.0 * scale) + 80.0) < 0.0001, "DPI coordinate conversion preserves logical Y");
    }

    smk::core::AppSettings extended;
    extended.wheel.shape = L"circle";
    extended.wheel.radius = 180;
    extended.wheel.extended_wheel.enabled = true;
    extended.wheel.extended_wheel.breakout_buffer_pixels = 18;
    for (int index = 0; index < smk::core::kExtendedSlotCount; ++index) {
        auto& slot = extended.wheel.extended_wheel.slots[static_cast<std::size_t>(index)];
        slot.enabled = true;
        slot.mode = L"hotkey";
        slot.hotkey = L"Ctrl+" + std::to_wstring(index);
        const auto geometry = smk::core::extended_slot_geometry(index, 6.0);
        expect(static_cast<int>(geometry.direction) == index / 3, "extended slots group three actions per direction");
        expect(std::abs((geometry.end_degrees - geometry.start_degrees) - 24.0) < 0.001,
            "extended visual gap is half of the configured gap on each side");
    }
    expect(smk::core::extended_wheel_available(extended), "extended wheel is available for enabled circle settings");
    expect(std::abs(smk::core::extended_ring_thickness(100) - 52.0) < 0.001,
        "extended ring preserves its minimum thickness");
    expect(smk::core::resolve_extended_direction(extended, 190, 0, -190,
        smk::core::ExtendedDirection::none) == smk::core::ExtendedDirection::none,
        "breakout buffer prevents early direction activation");
    expect(smk::core::resolve_extended_direction(extended, 210, 0, -210,
        smk::core::ExtendedDirection::none) == smk::core::ExtendedDirection::up,
        "pointer beyond the buffer activates the upper group");
    expect(smk::core::resolve_extended_direction(extended, 190, 190, 0,
        smk::core::ExtendedDirection::up) == smk::core::ExtendedDirection::up,
        "breakout buffer latches the current direction");
    expect(smk::core::hit_test_extended_slot(extended, smk::core::ExtendedDirection::up,
        0, -240) == 1, "top direction selects the middle upper action");
    expect(smk::core::hit_test_extended_slot(extended, smk::core::ExtendedDirection::up,
        -58.5, -191.3, 1) == 1, "extended selection hysteresis retains the previous slot");
    for (const double dpi : {1.0, 1.25, 1.5, 2.0}) {
        const auto visual = smk::core::make_extended_wheel_visual_layout(
            {-320.0 * dpi, 240.0 * dpi}, 180.0 * dpi, 4.0 * dpi,
            smk::core::extended_ring_thickness(180.0) * dpi, 6.0, 10.0 * dpi, dpi);
        expect(visual.slots.size() == smk::core::kExtendedSlotCount,
            "extended visual layout always exposes twelve slots");
        expect(visual.bounds.left < visual.center.x - visual.ring_outer_radius
            && visual.bounds.right > visual.center.x + visual.ring_outer_radius,
            "extended visual bounds include selected scale and glow");
        for (int index = 0; index < smk::core::kExtendedSlotCount; ++index) {
            const auto& slot = visual.slots[static_cast<std::size_t>(index)];
            expect(smk::core::extended_visual_slot_from_point(
                visual, slot.content_center.x, slot.content_center.y) == index,
                "preview hit testing shares the twelve-slot visual geometry");
            expect(slot.text_viewport_width > 0.0 && slot.content_height > 0.0,
                "extended slot visual layout provides text and icon budgets");
        }
    }
    expect(smk::core::extended_slot_position_label(0) == L"上1"
        && smk::core::extended_slot_position_label(4) == L"右2"
        && smk::core::extended_slot_position_label(11) == L"左3",
        "extended position labels match the managed direction groups");
    extended.wheel.extended_wheel.slots[1].enabled = false;
    expect(smk::core::hit_test_extended_slot(extended, smk::core::ExtendedDirection::up,
        0, -240) == -1, "unconfigured extended slots never execute");
    extended.wheel.shape = L"rectangle";
    expect(!smk::core::extended_wheel_available(extended), "rectangle wheels never expose the extended ring");

    for (const int count : {4, 6, 8}) {
        const double step = 360.0 / count;
        for (int index = 0; index < count; ++index) {
            const auto geometry = smk::core::make_circle_sector(
                {0, 0}, 42, 180, -90.0 + index * step, -90.0 + (index + 1) * step, 10);
            expect(std::abs(std::hypot(geometry.outer_start.x, geometry.outer_start.y) - 180.0) < 0.001,
                "rounded outer start remains on outer circle");
            expect(std::abs(std::hypot(geometry.inner_start.x, geometry.inner_start.y) - 42.0) < 0.001,
                "rounded inner start remains on inner circle");
        }
        const auto visual = smk::core::make_concentric_sector_metrics(80.0, 180.0, step);
        expect(visual.inner_radius > 80.0 && visual.outer_radius < 180.0,
            "visual sector bakes the managed base scale into concentric radii");
        expect(visual.side_inset > 0.0,
            "visual sector preserves the managed parallel side gap without radial wedges");
        expect(std::abs((visual.inner_radius - 80.0) - (180.0 - visual.outer_radius)) < 0.0001,
            "concentric visual sector uses symmetric radial inset");
    }

    const auto normalized = smk::core::normalize_preview_text(
        L"  first\r\nsecond\tvalue  ", L"fallback");
    expect(normalized == L"first\nsecond    value", "preview text normalizes line endings and tabs like managed UI");
    const auto wrapped = smk::core::wrap_preview_text_centered(
        L"alpha beta gamma delta epsilon", {80.0, 80.0, 80.0}, 12.0);
    expect(!wrapped.lines.empty() && wrapped.lines.size() <= 3, "preview text wraps into available visual lines");
    const auto ellipsis = smk::core::wrap_preview_text_centered(
        L"abcdefghijklmnopqrstuvwxyz", {30.0}, 12.0);
    expect(!ellipsis.lines.empty() && ellipsis.lines.front().back() == L'\u2026',
        "preview text adds an ellipsis when the final line overflows");
    const std::vector<double> widths{55.0, 70.0, 42.0};
    for (std::size_t count : {10'000U, 100'000U, 1'000'000U}) {
        const std::wstring source = std::wstring(count, L' ') + L"中文\r\nA\tB" + std::wstring(count, L'X');
        const auto started = std::chrono::steady_clock::now();
        const auto prefix = smk::core::normalize_preview_for_layout(source, L"", widths, 12.0);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        std::cout << "preview_leading_spaces=" << count << " elapsed_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() << '\n';
        expect(prefix.starts_with(L"中文\nA    B") && prefix.size() < 50,
            "前导空白只扫描一次，按扇区容量限制预览临时文本");
        const auto reference = smk::core::wrap_preview_text_centered(
            smk::core::normalize_preview_text(source, L""), widths, 12.0);
        const auto limited = smk::core::wrap_preview_text_centered(prefix, widths, 12.0);
        expect(reference.first_slot == limited.first_slot && reference.lines == limited.lines,
            "按布局生成的预览保留换行、制表符和溢出省略号");
    }
    for (const auto& source : {std::wstring(1200, L'\t'), std::wstring(L"中\r\n\r\n\t文"),
            L"first" + std::wstring(5000, L' ') + L"last"}) {
        const auto reference = smk::core::wrap_preview_text_centered(
            smk::core::normalize_preview_text(source, L"回退"), widths, 12.0);
        const auto limited = smk::core::wrap_preview_text_centered(
            smk::core::normalize_preview_for_layout(source, L"回退", widths, 12.0), widths, 12.0);
        expect(reference.first_slot == limited.first_slot && reference.lines == limited.lines,
            "长空白段、换行组合及全空白回退与完整文本排版一致");
    }
    const std::vector<smk::core::TextLineSlot> image_slots{
        {{100.0, 80.0}, 90.0}, {{100.0, 95.0}, 110.0}, {{100.0, 110.0}, 90.0},
    };
    const auto landscape = smk::core::compute_sector_image_layout(
        1600, 900, image_slots, 15.0, 40.0, 180.0, -90.0, 0.0);
    expect(landscape.width > landscape.height && landscape.width <= 160.0,
        "sector image layout preserves aspect ratio and stays in its content band");
}

void animation_tests() {
    smk::core::AnimationTrack show;
    show.begin(0.88, 1.0, 100.0, 58.0, smk::core::Easing::cubic_out);
    expect(std::abs(show.sample(100.0) - 0.88) < 0.0001, "show animation starts at 0.88");
    expect(show.sample(129.0) > 0.94, "show animation uses cubic ease out");
    expect(std::abs(show.sample(158.0) - 1.0) < 0.0001 && !show.active, "show animation completes at 58ms");
    smk::core::AnimationTrack hide;
    hide.begin(1.0, 0.94, 10.0, 60.0, smk::core::Easing::cubic_in);
    expect(hide.sample(40.0) > 0.98, "hide animation uses cubic ease in");
    expect(std::abs(hide.sample(70.0) - 0.94) < 0.0001, "hide animation completes at 60ms");
    smk::core::AnimationTrack selection;
    selection.set(1.0);
    expect(std::abs(selection.sample(0.0) - 1.0) < 0.0001, "static animation track preserves visible first-frame scale");
    selection.begin(1.0, 1.04, 0.0, 75.0, smk::core::Easing::quadratic_out);
    const double current = selection.sample(25.0);
    selection.begin(current, 1.0, 25.0, 75.0, smk::core::Easing::quadratic_out);
    expect(std::abs(selection.sample(25.0) - current) < 0.0001, "selection retargets from current scale without jumping");
    smk::core::AnimationTrack extended_hide;
    extended_hide.begin(1.0, 0.0, 0.0, 50.0, smk::core::Easing::quadratic_in);
    expect(extended_hide.sample(25.0) > 0.7, "extended direction hide uses quadratic ease in");
    expect(std::abs(extended_hide.sample(50.0)) < 0.0001 && !extended_hide.active,
        "extended direction hide reaches an exact transparent endpoint at 50ms");
}

void history_tests() {
    smk::core::ClipboardHistory large(8);
    smk::core::ClipboardEntry sheet;
    sheet.id = L"sheet";
    sheet.plain_text = std::wstring(1'000'000, L'值');
    sheet.tsv_text = sheet.plain_text;
    sheet.html_text = std::wstring(1'000'000, L'H');
    sheet.rtf_text = std::wstring(1'000'000, L'R');
    sheet.csv_text = std::wstring(1'000'000, L'C');
    large.add_or_promote(sheet);
    auto shared = smk::core::build_wheel_slots(large.snapshot_for_wheel(8), 8, false);
    const auto& copy = *shared[0].entry;
    expect(copy.plain_text.storage() == sheet.plain_text.storage()
        && copy.html_text.storage() == sheet.html_text.storage()
        && copy.rtf_text.storage() == sheet.rtf_text.storage()
        && copy.csv_text.storage() == sheet.csv_text.storage()
        && copy.tsv_text.storage() == sheet.plain_text.storage()
        && smk::core::paste_plain_text(copy, false).storage() == sheet.plain_text.storage()
        && large.payload_bytes() == 4'000'000 * sizeof(wchar_t), "轮盘、历史与原文粘贴共享大表格，载荷不重复计费");
    const auto snapshot_start = std::chrono::steady_clock::now();
    for (int index = 0; index < 1000; ++index) {
        auto slots = smk::core::build_wheel_slots(large.snapshot_for_wheel(8), 8, true);
        expect(slots.front().entry->html_text.storage() == sheet.html_text.storage(),
            "多次构造槽位不会深拷贝大表格");
    }
    std::cout << "table_snapshots=1000 payload_bytes=" << large.payload_bytes() << " elapsed_us="
        << std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - snapshot_start).count() << '\n';
    sheet.plain_text = L"changed";
    expect(copy.plain_text.size() == 1'000'000, "替换草稿不改变原始快照");
    large.toggle_lock(L"sheet");
    for (int index = 0; index < 7; ++index) {
        smk::core::ClipboardEntry object;
        object.id = std::to_wstring(index);
        auto payload = std::make_shared<smk::core::ClipboardNativePayload>();
        payload->sha256 = object.id;
        payload->formats.emplace_back();
        payload->total_bytes = 48ULL * 1024 * 1024; // 合成统计值，避免测试实际分配数百兆内存。
        object.native_image_payload = std::move(payload);
        large.add_or_promote(std::move(object));
    }
    expect(large.over_soft_budget() && large.entries().size() == 8 && large.entries().front().is_locked,
        "软预算不会删减八条完整历史或移动锁定项");
    large.clear();
    expect(!large.over_soft_budget() && !large.payload_bytes() && copy.plain_text.size() == 1'000'000,
        "清空历史不破坏在用的快照");

    smk::core::ClipboardHistory history(3);
    history.add_or_promote(entry(L"a", L"A"));
    history.add_or_promote(entry(L"b", L"B"));
    history.add_or_promote(entry(L"c", L"C"));
    expect(history.entries().front().plain_text == L"C", "new clipboard content is first");
    history.toggle_lock(L"b");
    history.add_or_promote(entry(L"d", L"D"));
    expect(history.entries().size() == 3, "history remains bounded");
    expect(history.entries()[1].id == L"b" && history.entries()[1].is_locked, "locked entry keeps its slot");
    history.clear_unlocked();
    expect(history.entries().size() == 1 && history.entries()[0].id == L"b", "clear retains locked entries");
    history.clear();
    expect(history.entries().empty(), "tray clear history matches the managed app and removes locked entries too");

    smk::core::ClipboardEntry image;
    image.id = L"image";
    image.is_image_content = true;
    image.image_png_bytes = std::make_shared<const std::vector<std::uint8_t>>(
        std::vector<std::uint8_t>(4U * 1024U * 1024U, static_cast<std::uint8_t>(0x5A)));
    image.preview_image_png_bytes = std::make_shared<const std::vector<std::uint8_t>>(
        std::vector<std::uint8_t>(1024U, static_cast<std::uint8_t>(0x2A)));
    auto native_payload = std::make_shared<smk::core::ClipboardNativePayload>();
    native_payload->sha256 = L"native-object-A";
    native_payload->formats.emplace_back();
    image.native_image_payload = native_payload;
    const auto original = image.image_png_bytes.get();
    const auto preview = image.preview_image_png_bytes.get();
    history.add_or_promote(std::move(image));
    const auto snapshot = history.snapshot_for_wheel(3);
    const auto wheel_slots = smk::core::build_wheel_slots(snapshot, 4, true);
    expect(snapshot.front().image_png_bytes.get() == original
        && snapshot.front().preview_image_png_bytes.get() == preview
        && wheel_slots.front().entry->image_png_bytes.get() == original
        && wheel_slots.front().entry->native_image_payload.get() == native_payload.get(),
        "history and wheel snapshots share immutable image bytes instead of copying large payloads");

    // 相同预览不代表相同对象；原始对象摘要参与历史去重，普通图片继续保留。
    smk::core::ClipboardHistory object_history(5);
    auto first_object = snapshot.front();
    first_object.id = L"object-A";
    first_object.image_hash = L"same-preview";
    object_history.add_or_promote(first_object);
    auto second_object = first_object;
    second_object.id = L"object-B";
    auto different_payload = std::make_shared<smk::core::ClipboardNativePayload>(*native_payload);
    different_payload->sha256 = L"native-object-B";
    second_object.native_image_payload = different_payload;
    object_history.add_or_promote(second_object);
    expect(object_history.entries().size() == 2,
        "identical image previews retain different native object payloads");
    first_object.id = L"object-A-recopy";
    object_history.add_or_promote(first_object);
    expect(object_history.entries().size() == 2 && object_history.entries().front().id == first_object.id,
        "matching native payload and preview promote the existing history item");
    auto flattened_image = first_object;
    flattened_image.id = L"flattened-image";
    flattened_image.native_image_payload.reset();
    object_history.import_backfill(flattened_image);
    expect(object_history.entries().size() == 3,
        "flattened system history cannot replace an editable image object snapshot");
}

void paste_tests() {
    auto single = entry(L"single", L"value");
    single.looks_like_single_cell = true;
    expect(smk::core::resolve_paste_mode(single, smk::core::PasteMode::smart) == smk::core::PasteMode::plain_text,
        "single spreadsheet cell uses plain text");
    auto table = entry(L"table", L"a\tb");
    table.looks_like_spreadsheet = true;
    table.html_text = L"<table></table>";
    expect(smk::core::resolve_paste_mode(table, smk::core::PasteMode::smart) == smk::core::PasteMode::formatted,
        "formatted spreadsheet uses formatted paste");
    auto html = entry(L"html", L"rich text");
    html.html_text = L"<b>rich text</b>";
    expect(smk::core::resolve_paste_mode(html, smk::core::PasteMode::smart) == smk::core::PasteMode::formatted,
        "non-spreadsheet HTML uses formatted paste like the managed app");
    auto rtf = entry(L"rtf", L"rich text");
    rtf.rtf_text = L"{\\rtf1 rich text}";
    expect(smk::core::resolve_paste_mode(rtf, smk::core::PasteMode::smart) == smk::core::PasteMode::formatted,
        "RTF-only content uses formatted paste like the managed app");
    auto merged = entry(L"merged", L"value");
    merged.looks_like_single_cell = true;
    merged.html_text = L"<TaBlE><tr><td>value</td></tr></TaBlE>";
    expect(smk::core::resolve_paste_mode(merged, smk::core::PasteMode::smart) == smk::core::PasteMode::formatted,
        "single-cell text with case-insensitive table HTML preserves formatting");
    auto image = entry(L"image", L"browser fallback text");
    image.is_image_content = true;
    expect(smk::core::resolve_paste_mode(image, smk::core::PasteMode::smart) == smk::core::PasteMode::formatted,
        "image content always uses the image/formatted path");
    expect(smk::core::can_skip_clipboard_write(single, smk::core::PasteMode::plain_text, L"value"),
        "matching plain Unicode text skips the redundant clipboard rewrite");
    expect(!smk::core::can_skip_clipboard_write(html, smk::core::PasteMode::formatted, L"rich text"),
        "matching text cannot skip a required HTML clipboard payload");
    expect(!smk::core::can_skip_clipboard_write(image, smk::core::PasteMode::formatted, image.plain_text),
        "matching fallback text cannot skip an image clipboard payload");
    const auto cleaned = smk::core::clean_spreadsheet_plain_text(
        L"  A\t“B”\r\n C　'D'\n\n中文，123");
    expect(cleaned == L"AB\r\nCD\n\n中文，123",
        "spreadsheet text cleaning removes horizontal space and quotes while preserving line endings and punctuation");
    expect(smk::core::clean_spreadsheet_plain_text(L"\r\n \t\u3000\u00a0\uFEFF“首 句”\r\n\r\n'尾句' \t\u3000\r\n\n")
        == L"首句\r\n\r\n尾句", "清洗覆盖首尾空白、引号与空行，并保留正文内部空行");
    expect(smk::core::clean_spreadsheet_plain_text(L"\r\n \t\u2028\u2029“”\r\n").empty(),
        "只有空白、引号与换行的内容清洗后为空");
    expect(smk::core::clean_spreadsheet_plain_text(L"").empty(), "空文本清洗安全返回空文本");
    expect(smk::core::clean_spreadsheet_plain_text(
        L"\r\n“第一 句。”\r\n\r第二\n句！\u0085第三\u2028句？\u2029结束。\r\n", true)
        == L"第一句。第二句！第三句？结束。", "换行清洗覆盖不同换行符，直接拼接且保留正文标点");
    expect(smk::core::paste_plain_text(table, false) == table.plain_text,
        "disabled spreadsheet text cleaning preserves the original text");
    expect(smk::core::paste_plain_text(single, true) == single.plain_text,
        "non-spreadsheet text is never cleaned by the spreadsheet option");
    auto plain_table = entry(L"plain-table", L" A\t“B”");
    plain_table.looks_like_spreadsheet = true;
    const auto cleaned_table = smk::core::paste_plain_text(plain_table, true);
    expect(cleaned_table == L"AB", "spreadsheet paste text uses the configured cleaner");
    expect(!smk::core::can_skip_clipboard_write(
        plain_table, smk::core::PasteMode::formatted, plain_table.plain_text, cleaned_table),
        "clipboard skip comparison uses cleaned output instead of the original spreadsheet text");
    expect(smk::core::can_skip_clipboard_write(
        plain_table, smk::core::PasteMode::formatted, cleaned_table, cleaned_table),
        "clipboard skip comparison accepts an existing cleaned plain-only spreadsheet payload");
    plain_table.plain_text = L"\r\n“第一 行”\r\n第二行\r\n";
    expect(smk::core::paste_plain_text(plain_table, true, false) == L"第一行\r\n第二行"
        && smk::core::paste_plain_text(plain_table, true, true) == L"第一行第二行",
        "换行子选项只在开启时移除正文内部换行");
    expect(smk::core::paste_plain_text(plain_table, false, true) == plain_table.plain_text,
        "即使传入开启的子选项，父清洗关闭也保持原文");
    plain_table.looks_like_spreadsheet = false;
    expect(smk::core::paste_plain_text(plain_table, true, true) == plain_table.plain_text,
        "换行清洗沿用父选项的表格范围，普通文本保持原文");
    plain_table.looks_like_spreadsheet = true;
    plain_table.display_text = plain_table.plain_text;
    plain_table.plain_text.clear();
    expect(smk::core::paste_plain_text(plain_table, true, true) == L"第一行第二行",
        "只有显示文本的表格条目也使用相同换行清洗策略");
}

} // namespace

int main() {
    const auto executable_directory = std::filesystem::temp_directory_path() / L"超级中键 名称测试";
    const auto english_executable = std::filesystem::absolute(executable_directory / L"super-middle-key.exe");
    const auto canonical_target = smk::updater::canonical_executable_target(
        english_executable, L"超级中键.exe");
    expect(canonical_target == executable_directory / L"超级中键.exe",
        "an English release asset is redirected to the canonical Chinese executable name");
    expect(!smk::updater::canonical_executable_target(
        executable_directory / L"超级中键.EXE", L"超级中键.exe"),
        "canonical executable name comparison is case insensitive");
    expect(!smk::updater::canonical_executable_target(
        english_executable, L"nested\\超级中键.exe"),
        "canonical executable name rejects directory traversal");

    expect(smk::updater::production_update_ui_enabled,
        "production native builds expose the updater UI");
    settings_tests();
    quick_settings_tests();
    layout_tests();
    animation_tests();
    history_tests();
    paste_tests();
    if (failures == 0) std::cout << "Native core tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
