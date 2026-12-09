#pragma once

#include "core/Settings.h"

#include <string_view>
#include <vector>

namespace smk::core {

enum class QuickSetting {
    quick_copy,             // 快捷复制。
    capture_images,         // 捕获图片。
    clean_spreadsheet_text, // 表格文本清洗。
    clean_line_breaks,      // 换行清洗。
    clear_history,          // 清空历史。
};

struct QuickSettingItem {
    QuickSetting setting;   // 设置项标识。
    std::wstring_view name;  // 轮盘显示名称。
    bool is_action;         // 是否为一次性动作。
    bool enabled;           // 开关是否开启，或动作是否待执行。
};

class QuickSettingsDraft {
public:
    QuickSettingsDraft();
    explicit QuickSettingsDraft(const AppSettings& settings) noexcept;

    [[nodiscard]] std::vector<QuickSettingItem> items() const;
    void toggle(QuickSetting setting) noexcept;
    void apply_to(AppSettings& settings) const noexcept; // 写入草稿中的完整开关状态。
    void apply_changes_to(AppSettings& settings) const noexcept; // 只合并本次修改的设置项。
    [[nodiscard]] bool has_setting_changes(const AppSettings& settings) const noexcept;
    [[nodiscard]] bool clear_history_pending() const noexcept { return clear_history_pending_; }

private:
    struct SwitchValues {
        explicit SwitchValues(const AppSettings& settings) noexcept;
        void apply_to(AppSettings& settings) const noexcept;
        bool operator==(const SwitchValues&) const noexcept = default;

        bool quick_copy;              // 快捷复制开关。
        bool capture_images;          // 捕获图片开关。
        bool clean_spreadsheet_text;  // 表格文本清洗开关。
        bool clean_line_breaks;       // 换行清洗开关。
    };

    [[nodiscard]] SwitchValues merge_changes(SwitchValues current) const noexcept;

    SwitchValues initial_;           // 进入设置轮盘时的开关基线。
    SwitchValues values_;            // 当前草稿开关。
    bool clear_history_pending_ = false; // 清空历史待执行状态。
};

} // namespace smk::core
