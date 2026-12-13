#pragma once

#include <array>

namespace smk::ui {

struct UiRect {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;

    [[nodiscard]] double right() const noexcept { return x + width; }
    [[nodiscard]] double bottom() const noexcept { return y + height; }
    [[nodiscard]] bool contains(double px, double py) const noexcept {
        return px >= x && px <= right() && py >= y && py <= bottom();
    }
};

struct SettingsChromeLayout {
    UiRect title_bar{};
    UiRect tab_bar{};
    UiRect page_viewport{};
    UiRect footer{};
    UiRect minimize_button{};
    UiRect maximize_button{};
    UiRect close_caption_button{};
    std::array<UiRect, 3> tabs{};
    UiRect save_button{};
    UiRect close_button{};
};

struct BasicPageLayout {
    UiRect card{}; // 轮盘外观卡片。
    UiRect clipboard_card{}; // 剪贴板功能卡片。
    UiRect startup_card{}; // 启动与权限卡片。
    UiRect six_sectors_radio{}; // 六扇区单选项。
    UiRect eight_sectors_radio{}; // 八扇区单选项。
    std::array<UiRect, 3> sliders{};
    std::array<UiRect, 3> values{};
    std::array<UiRect, 5> rows{}; // 设置行，绘制与控件共用定位基准。
    std::array<UiRect, 5> icons{}; // 行图标区域。
    std::array<UiRect, 5> titles{}; // 设置名称区域。
    std::array<UiRect, 5> descriptions{}; // 辅助说明区域。
    std::array<UiRect, 5> switches{};
    UiRect line_break_row{}; // 依附表格清洗的紧凑子选项行。
    UiRect line_break_title{}; // 换行清洗名称。
    UiRect line_break_description{}; // 拼接行为说明。
    UiRect line_break_switch{}; // 小尺寸换行清洗开关。
    double content_height = 0.0;
};

struct WheelPageLayout {
    bool application = false; // 当前编辑器处于应用模式
    UiRect top_card{};
    UiRect extended_switch{};
    UiRect breakout_slider{};
    UiRect breakout_value{};
    UiRect preview_card{};
    UiRect preview{};
    UiRect editor_card{};
    UiRect slot_mode{};
    UiRect slot_name{};
    UiRect slot_action{};
    UiRect slot_value{};
    UiRect slot_behavior{};
    UiRect browser_url{};
    double hotkey_content_height = 0.0;
    double shortcut_content_height = 0.0;
};

enum class AboutUpdatePresentation {
    compact,
    release,
    transfer,
    completed,
    launching,
};

struct AboutPageLayout {
    UiRect update_card{};
    UiRect product_card{};
    UiRect update_status{};
    UiRect check_update{};
    UiRect install_update{};
    UiRect pause_resume{};
    UiRect background{};
    UiRect switch_node{};
    UiRect cancel{};
    UiRect acceleration{};
    UiRect progress{};
    UiRect progress_summary{};
    UiRect release_notes_card{};
    UiRect release_notes_title{};
    UiRect release_notes{};
    UiRect release_notes_scroll_track{};
    UiRect repository_link{};
    double content_height = 0.0;
};

[[nodiscard]] SettingsChromeLayout make_settings_chrome_layout(double width, double height) noexcept;
[[nodiscard]] BasicPageLayout make_basic_page_layout(double width) noexcept;
[[nodiscard]] WheelPageLayout make_wheel_page_layout(double width, double viewport_height, bool application = false) noexcept;
[[nodiscard]] AboutPageLayout make_about_page_layout(double width, double viewport_height,
    AboutUpdatePresentation presentation) noexcept;

} // namespace smk::ui
