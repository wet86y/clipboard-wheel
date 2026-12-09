#include "core/QuickSettingsWheel.h"

namespace smk::core {

QuickSettingsDraft::QuickSettingsDraft() : QuickSettingsDraft(AppSettings{}) {}

QuickSettingsDraft::QuickSettingsDraft(const AppSettings& settings) noexcept
    : initial_(settings), values_(initial_) {
    initial_.clean_line_breaks = initial_.clean_spreadsheet_text && initial_.clean_line_breaks;
    values_ = initial_;
}

QuickSettingsDraft::SwitchValues::SwitchValues(const AppSettings& settings) noexcept
    : quick_copy(settings.wheel.quick_copy),
      capture_images(settings.clipboard.capture_images),
      clean_spreadsheet_text(settings.clipboard.clean_spreadsheet_plain_text),
      clean_line_breaks(settings.clipboard.clean_spreadsheet_line_breaks) {}

void QuickSettingsDraft::SwitchValues::apply_to(AppSettings& settings) const noexcept {
    settings.wheel.quick_copy = quick_copy;
    settings.clipboard.capture_images = capture_images;
    settings.clipboard.clean_spreadsheet_plain_text = clean_spreadsheet_text;
    settings.clipboard.clean_spreadsheet_line_breaks = clean_line_breaks;
}

std::vector<QuickSettingItem> QuickSettingsDraft::items() const {
    return {
        {QuickSetting::quick_copy, L"快捷复制", false, values_.quick_copy},
        {QuickSetting::capture_images, L"捕获图片", false, values_.capture_images},
        {QuickSetting::clean_spreadsheet_text, L"表格文本清洗", false, values_.clean_spreadsheet_text},
        {QuickSetting::clean_line_breaks, L"换行清洗", false, values_.clean_line_breaks},
        {QuickSetting::clear_history, L"清空历史", true, clear_history_pending_},
    };
}

void QuickSettingsDraft::toggle(QuickSetting setting) noexcept {
    switch (setting) {
    case QuickSetting::quick_copy:
        values_.quick_copy = !values_.quick_copy;
        break;
    case QuickSetting::capture_images:
        values_.capture_images = !values_.capture_images;
        break;
    case QuickSetting::clean_spreadsheet_text:
        values_.clean_spreadsheet_text = !values_.clean_spreadsheet_text;
        if (!values_.clean_spreadsheet_text) values_.clean_line_breaks = false;
        break;
    case QuickSetting::clean_line_breaks:
        values_.clean_line_breaks = !values_.clean_line_breaks;
        if (values_.clean_line_breaks) values_.clean_spreadsheet_text = true;
        break;
    case QuickSetting::clear_history:
        clear_history_pending_ = !clear_history_pending_;
        break;
    }
}

void QuickSettingsDraft::apply_to(AppSettings& settings) const noexcept {
    values_.apply_to(settings);
}

QuickSettingsDraft::SwitchValues QuickSettingsDraft::merge_changes(SwitchValues current) const noexcept {
    if (values_.quick_copy != initial_.quick_copy) current.quick_copy = values_.quick_copy;
    if (values_.capture_images != initial_.capture_images) current.capture_images = values_.capture_images;
    if (values_.clean_spreadsheet_text != initial_.clean_spreadsheet_text
        || values_.clean_line_breaks != initial_.clean_line_breaks) {
        current.clean_spreadsheet_text = values_.clean_spreadsheet_text;
        current.clean_line_breaks = values_.clean_line_breaks;
    }
    return current;
}

void QuickSettingsDraft::apply_changes_to(AppSettings& settings) const noexcept {
    merge_changes(SwitchValues(settings)).apply_to(settings);
}

bool QuickSettingsDraft::has_setting_changes(const AppSettings& settings) const noexcept {
    const SwitchValues current(settings);
    return merge_changes(current) != current;
}

} // namespace smk::core
