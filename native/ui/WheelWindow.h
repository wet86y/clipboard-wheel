#pragma once

#include "core/Animation.h"
#include "core/ExtendedWheel.h"
#include "core/QuickSettingsWheel.h"
#include "core/Settings.h"
#include "core/WheelInteraction.h"
#include "core/WheelSelection.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace smk::ui {

class WheelWindow final {
public:
    WheelWindow() = default;
    ~WheelWindow();
    bool create(HINSTANCE instance);
    [[nodiscard]] bool show(POINT center, std::vector<smk::core::WheelSlot> slots,
        const smk::core::AppSettings& settings,
        std::optional<smk::core::WheelAppearance> preview = std::nullopt);
    // 原位进入设置轮盘，保留当前窗口中心、尺寸和显示缩放。
    [[nodiscard]] bool show_quick_settings(const smk::core::QuickSettingsDraft& draft);
    // 原位返回普通轮盘并刷新已生效的历史与配置。
    [[nodiscard]] bool show_clipboard_slots(std::vector<smk::core::WheelSlot> slots,
        const smk::core::AppSettings& settings);
    [[nodiscard]] bool refresh_quick_settings(const smk::core::QuickSettingsDraft& draft);
    [[nodiscard]] bool is_quick_settings() const noexcept { return quick_settings_mode_; }
    [[nodiscard]] bool is_center_point(POINT point) const noexcept;
    [[nodiscard]] std::optional<smk::core::QuickSetting> selected_quick_setting() const noexcept;
    // 右键使用实际点位精确命中，不沿用悬停时的边界滞后。
    [[nodiscard]] std::optional<smk::core::QuickSetting> precise_quick_setting_at(POINT point) const noexcept;
    void update_pointer(POINT screen_point);
    void hide();
    void hide_immediately();
    void release_unused_cache() noexcept; // 历史超过软预算时清理不可见窗口的资源。
    void set_failure_callback(std::function<void()> callback) {
        failure_callback_ = std::move(callback);
    }
    [[nodiscard]] bool visible() const noexcept { return visible_ && !hiding_; }
    [[nodiscard]] HRESULT creation_error() const noexcept { return creation_error_; }
    [[nodiscard]] int selected_index() const noexcept { return selected_index_; }
    [[nodiscard]] int selected_extended_slot() const noexcept { return selected_extended_slot_; }
    [[nodiscard]] smk::core::ExtendedDirection active_extended_direction() const noexcept {
        return active_extended_direction_;
    }
    [[nodiscard]] const smk::core::ClipboardEntry* selected_entry() const noexcept;
    [[nodiscard]] smk::core::WheelSelection selection() const;
    bool refresh_selected_lock(bool locked);
    [[nodiscard]] std::size_t nontransparent_slot_count_for_testing() const noexcept;
    [[nodiscard]] std::size_t cached_text_line_count_for_testing() const noexcept;
    [[nodiscard]] std::size_t cached_image_preview_count_for_testing() const noexcept;
    [[nodiscard]] std::size_t multiline_text_layout_count_for_testing() const noexcept;
    [[nodiscard]] std::size_t visible_extended_slot_count_for_testing() const noexcept;
    [[nodiscard]] std::size_t cached_extended_icon_count_for_testing() const noexcept;
    [[nodiscard]] bool extended_slot_has_marquee_for_testing(int slot_index) const noexcept;
    [[nodiscard]] std::size_t quick_setting_count_for_testing() const noexcept { return quick_items_.size(); }
    [[nodiscard]] int quick_setting_detail_level_for_testing(int index) const noexcept;
    [[nodiscard]] bool quick_setting_enabled_for_testing(int index) const noexcept;
    [[nodiscard]] bool quick_setting_has_marquee_for_testing(int index) const noexcept;
    [[nodiscard]] bool quick_setting_has_name_for_testing(int index) const noexcept;
    [[nodiscard]] double quick_setting_name_width_for_testing(int index) const noexcept;
    [[nodiscard]] std::uint32_t rendered_frame_count_for_testing() const noexcept { return rendered_frames_; }

    [[nodiscard]] double opacity_for_testing() const noexcept { return global_opacity_; } // 当前帧实际不透明度。
    [[nodiscard]] double first_visible_ms_for_testing() const noexcept { return first_visible_ms_; } // 从显示请求到首个非透明帧。
    [[nodiscard]] std::size_t layout_hits_for_testing() const noexcept { return layout_hits_; } // 实际复用的主轮盘排版数量。
    void force_timer_failure_for_testing(bool enabled) noexcept { force_timer_failure_ = enabled; } // 注入两种时钟均不可用。
    void force_surface_failure_for_testing(bool enabled) noexcept { force_surface_failure_ = enabled; } // 注入连续设备丢失。

private:
    static constexpr UINT kIconMessage = WM_APP + 74; // 图标异步结果就绪，重新查询当前槽位。
    static constexpr double kAnimationFrameMs = 1000.0 / 60.0;
    static constexpr UINT kAnimationTickMessage = WM_APP + 73;

    struct CachedTextLine {
        D2D1_POINT_2F origin{};
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    };

    struct SlotVisualCache {
        // 只记住来源身份，不延长历史载荷的生命周期。
        std::weak_ptr<const std::wstring> plain_source, display_source; // 文本与备用文字。
        std::weak_ptr<const std::vector<std::uint8_t>> image_source; // 显式缩略图。
        bool quick{}, occupied{}, image{}; // 快捷复制、有效槽位和图片类型。
        Microsoft::WRL::ComPtr<ID2D1Geometry> geometry;
        Microsoft::WRL::ComPtr<ID2D1Geometry> image_clip;
        Microsoft::WRL::ComPtr<ID2D1Layer> content_layer;
        Microsoft::WRL::ComPtr<ID2D1Layer> image_layer;
        std::vector<CachedTextLine> text_lines;
        D2D1_RECT_F image_destination{};
        D2D1_POINT_2F selection_origin{};
        bool has_image_destination = false;
    };

    struct ExtendedVisualCache {
        Microsoft::WRL::ComPtr<ID2D1Geometry> geometry;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> icon;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> text_layout;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> marquee_layout;
        D2D1_RECT_F icon_destination{};
        D2D1_RECT_F text_viewport{};
        D2D1_POINT_2F content_center{};
        float marquee_cycle_width = 0.0f;
        bool configured = false;
    };

    struct QuickVisualCache { // 设置扇区的几何、分级内容和滚动缓存。
        Microsoft::WRL::ComPtr<ID2D1Geometry> geometry; // 设置扇区路径。
        Microsoft::WRL::ComPtr<ID2D1Layer> content_layer; // 内容裁剪层。
        Microsoft::WRL::ComPtr<IDWriteTextLayout> name_layout; // 名称文字布局。
        Microsoft::WRL::ComPtr<IDWriteTextLayout> status_layout; // 开关或待执行状态布局。
        Microsoft::WRL::ComPtr<IDWriteTextLayout> marquee_layout; // 长名称循环布局。
        D2D1_RECT_F name_viewport{}; // 名称可见区域。
        D2D1_RECT_F icon_bounds{}; // 图标区域。
        D2D1_POINT_2F status_origin{}; // 状态文字位置。
        D2D1_POINT_2F name_rotation_center{}; // 极窄圆环名称的旋转中心。
        float name_rotation_degrees = 0.0f; // 极窄圆环采用正向切线排版，其余尺寸保持水平。
        float marquee_cycle_width = 0.0f; // 一个滚动周期的宽度。
        int detail_level = 0; // 3=图标名称状态，2=名称状态，1=仅名称，0=无可用内容空间。
    };

    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    bool ensure_surface(UINT width, UINT height);
    void discard_surface();
    void rebuild_image_cache();
    void rebuild_visual_cache();
    void rebuild_extended_visual_cache();
    void rebuild_quick_visual_cache(); // 按设置数量和实际几何空间生成内容。
    void reset_mode_selection(std::size_t count); // 清理跨轮盘模式的选择与动画。
    bool rebuild_brush_cache();
    [[nodiscard]] bool render_frame();
    [[nodiscard]] bool render_or_fail();
    void update_animation();
    void arm_animation_timer(); // 按下一帧或曲线终点单次唤醒。
    void settle_animation(); // 无法计时则直接进入最终状态。
    [[nodiscard]] double animation_due_ms() const noexcept; // 含短于帧周期的曲线最后一帧。
    [[nodiscard]] Microsoft::WRL::ComPtr<ID2D1Bitmap> extended_icon(std::size_t index); // 在界面线程构造位图。
    void refresh_extended_icon(std::size_t index); // 收到异步通知时仅重建有效图标。
    void ensure_animation_timer();
    void stop_animation_timer();
    [[nodiscard]] bool animation_active() const noexcept;
    [[nodiscard]] double now_ms() const noexcept;
    [[nodiscard]] UINT dpi_for_point(POINT point) const noexcept;

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> create_sector_geometry(
        D2D1_POINT_2F center,
        float inner_radius,
        float outer_radius,
        float start_angle,
        float end_angle,
        float corner_radius) const;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> create_parallel_inset_sector_geometry(
        D2D1_POINT_2F center, float inner_radius, float outer_radius,
        float start_angle, float end_angle, float side_inset) const;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> create_parallel_rounded_sector_geometry(
        D2D1_POINT_2F center, float inner_radius, float outer_radius,
        float start_angle, float end_angle, float side_inset, float corner_radius) const;
    void draw_circle();
    void draw_quick_settings();
    void draw_quick_icon(smk::core::QuickSetting setting, const D2D1_RECT_F& bounds);
    void draw_extended_actions();
    void draw_center_disk();
    void draw_cached_content(std::size_t index);
    [[nodiscard]] ID2D1SolidColorBrush* brush_for_slot(
        const smk::core::WheelSlot& slot, bool selected) const noexcept;
    [[nodiscard]] float effective_dead_zone_radius() const noexcept;
    void update_selection(int main_index, int extended_index, POINT screen_point, double dx, double dy);
    void set_active_extended_direction(smk::core::ExtendedDirection direction);
    [[nodiscard]] D2D1_COLOR_F parse_color(const std::wstring& value, float alpha = 1.0f) const noexcept;

    HINSTANCE instance_ = nullptr;
    HWND window_ = nullptr;
    HDC memory_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ previous_bitmap_ = nullptr;
    void* dib_pixels_ = nullptr;
    UINT surface_width_ = 0;
    UINT surface_height_ = 0;
    POINT center_screen_{};
    POINT window_origin_{};
    smk::core::WheelCoordinateSpace coordinates_{};
    std::optional<smk::core::WheelAppearance> session_preview_; // 本次按住中键期间保持几何、命中与透明度一致。
    smk::core::AppSettings settings_{};
    std::vector<smk::core::WheelSlot> slots_;
    bool quick_settings_mode_ = false; // 当前是否显示设置轮盘。
    std::vector<smk::core::QuickSettingItem> quick_items_; // 本次草稿中的可用设置项目。
    std::vector<QuickVisualCache> quick_visual_cache_; // 设置项目显示缓存。
    std::vector<Microsoft::WRL::ComPtr<ID2D1Bitmap>> image_cache_;
    std::vector<SlotVisualCache> visual_cache_;
    std::vector<ExtendedVisualCache> extended_visual_cache_;
    smk::core::ExtendedWheelVisualLayout extended_visual_layout_{};
    std::vector<smk::core::AnimationTrack> selection_tracks_;
    std::vector<double> selection_scales_;
    std::vector<smk::core::AnimationTrack> extended_visibility_tracks_;
    std::vector<smk::core::AnimationTrack> extended_visibility_scale_tracks_;
    std::vector<smk::core::AnimationTrack> extended_selection_tracks_;
    std::vector<double> extended_visibilities_;
    std::vector<double> extended_visibility_scales_;
    std::vector<double> extended_selection_scales_;
    int selected_index_ = -1;
    int selected_extended_slot_ = -1;
    smk::core::ExtendedDirection active_extended_direction_ = smk::core::ExtendedDirection::none;
    double extended_selection_started_ms_ = -1.0;
    bool visible_ = false;
    bool hiding_ = false;
    std::uint64_t visual_generation_ = 0;
    std::uint32_t rendered_frames_ = 0;
    double global_scale_ = 1.0;
    double global_opacity_ = 1.0;
    double show_started_ms_ = -1.0;
    double hide_started_ms_ = -1.0;
    double selection_started_ms_ = -1.0;
    unsigned animation_milestones_ = 0;
    smk::core::AnimationTrack global_scale_track_{};
    smk::core::AnimationTrack global_opacity_track_{};
    LARGE_INTEGER performance_frequency_{};
    double next_animation_frame_ms_ = -1.0;
    double last_animation_frame_ms_ = -1.0;
    std::uint32_t skipped_animation_frames_ = 0;
    std::atomic_uint64_t timer_generation_{0}; // 有效时钟代次，零表示已停止。
    std::atomic_uint64_t animation_tick_pending_{0}; // 尚未消费的刷新代次，零表示无积压。
    std::uint64_t timer_serial_ = 0; // 单调时钟编号，避免旧消息驱动新轮盘。
    UINT_PTR fallback_timer_ = 0; // 窗口定时器使用当前代次为标识。
    bool force_timer_failure_ = false; // 回归测试用，默认关闭。
    bool force_surface_failure_ = false; // 回归测试用，默认关闭。
    bool trim_on_hide_ = false; // 可见期间收到回收请求时延后释放。
    bool brushes_ready_ = false; // 画刷全部就绪才允许绘制。
    bool rebuilding_surface_ = false; // 限制单帧设备重建次数。
    UINT font_dpi_ = 0; // 已准备的字体缩放。
    double cached_radius_ = -1.0, cached_inner_ = -1.0, cached_scale_ = -1.0; // 当前布局缓存参数。
    std::size_t layout_hits_ = 0; // 累计命中布局缓存次数。
    double requested_ms_ = 0.0, first_visible_ms_ = -1.0; // 本次唤起时刻和首帧可见耗时。
    bool high_resolution_timer_active_ = false;
    bool waitable_timer_high_resolution_ = false;
    HANDLE animation_waitable_timer_ = nullptr;
    HANDLE animation_shutdown_event_ = nullptr;
    std::thread animation_timer_thread_;
    HRESULT creation_error_ = S_OK;
    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> render_target_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> text_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> quick_copy_text_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> extended_text_format_;
    Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis_sign_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> normal_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hover_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> locked_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> locked_hover_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> quick_copy_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> empty_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> center_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> text_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> quick_on_text_brush_; // 开启状态的荧光绿文字。
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> quick_off_text_brush_; // 关闭状态的灰色文字。
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> quick_copy_text_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> extended_normal_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> extended_configured_brush_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> extended_selected_brush_;
    std::function<void()> failure_callback_;
};

} // namespace smk::ui
