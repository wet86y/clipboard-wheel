#pragma once

#include <array>
#include <string>

namespace smk::core {

inline constexpr int kCurrentSettingsVersion = 4;
inline constexpr int kExtendedSlotCount = 12;

struct ExtendedWheelActionSlot {
    int slot_index = 0;
    bool enabled = false;
    std::wstring name;
    std::wstring mode = L"none";
    std::wstring hotkey;
    std::wstring shortcut_path;
    std::wstring browser_launch_url;
    std::wstring second_trigger_behavior = L"minimize";

    [[nodiscard]] bool configured() const noexcept;
    [[nodiscard]] std::wstring display_name() const;
};

struct ExtendedWheelSettings {
    bool enabled = false;
    double breakout_buffer_pixels = 18.0;
    std::array<ExtendedWheelActionSlot, kExtendedSlotCount> slots{};
};

struct WheelSettings {
    std::wstring shape = L"circle"; // 轮盘形状兼容字段，统一归一化为圆形。
    int sector_count = 6; // 剪贴板轮盘扇区数，有效值为六或八。
    double radius = 180.0;
    double inner_dead_zone_radius = 42.0;
    double opacity = 0.88;
    bool show_at_cursor = true;
    bool animation_enabled = true;
    int max_preview_chars = 32;
    double sector_gap_degrees = 3.0;
    double sector_gap_pixels = 4.0; // 旧矩形轮盘的像素间距，保留配置读写兼容。
    double selected_sector_scale = 1.08;
    bool quick_copy = true;
    ExtendedWheelSettings extended_wheel{};
};

// 轮盘外观临时预览。只传三个数值，不携带未保存的绑定、剪贴板或权限开关。
struct WheelAppearance {
    double radius; // 外圈半径，逻辑像素。
    double inner_dead_zone_radius; // 中心死区半径，逻辑像素。
    double opacity; // 轮盘不透明度。

    void apply_to(WheelSettings& wheel) const noexcept {
        wheel.radius = radius;
        wheel.inner_dead_zone_radius = inner_dead_zone_radius;
        wheel.opacity = opacity;
    }
};

struct ThemeSettings {
    std::wstring background_color = L"#202020";
    std::wstring sector_color = L"#2D2D2D";
    std::wstring sector_hover_color = L"#3F6AFF";
    std::wstring sector_border_color = L"#666666";
    std::wstring text_color = L"#FFFFFF";
    std::wstring muted_text_color = L"#BBBBBB";
    std::wstring center_color = L"#111111";
};

struct MouseSettings {
    bool middle_button_capture_enabled = true;
};

struct ClipboardSettings {
    int max_history_items = 8;
    bool capture_images = false;
    bool clean_spreadsheet_plain_text = false; // 表格纯文本清洗：删除空白和引号。
    bool clean_spreadsheet_line_breaks = false; // 换行清洗子选项：将表格纯文本拼接为一段。
};

struct UpdateSettings {
    bool use_acceleration_nodes = true;
};

struct AppSettings {
    int settings_version = kCurrentSettingsVersion;
    bool is_first_run = true;
    bool auto_start_enabled = false;
    bool run_as_administrator_enabled = false;
    WheelSettings wheel{};
    ThemeSettings theme{};
    MouseSettings mouse{};
    ClipboardSettings clipboard{};
    UpdateSettings update{};
};

void initialize_slot_indices(AppSettings& settings) noexcept;
void normalize_settings(AppSettings& settings) noexcept;

} // namespace smk::core
