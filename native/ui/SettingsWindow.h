#pragma once

#include "core/ExtendedWheel.h"
#include "core/Settings.h"
#include "platform/windows/HotkeyCaptureHook.h"
#include "platform/windows/HotkeyCodec.h"
#include "platform/windows/ManagedShortcutStore.h"
#include "platform/windows/ShortcutDropTarget.h"
#include "ui/SettingsVisualLayout.h"
#include "updater/UpdateTypes.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace smk::ui {

class SettingsWindow final {
public:
    void cancel_input_for_reset(); // 强制停止快捷键录制并刷新显示，不保存草稿。
    using SaveCallback = std::function<std::optional<smk::core::AppSettings>(const smk::core::AppSettings&)>;

    ~SettingsWindow();
    bool create(HINSTANCE instance, SaveCallback save, smk::updater::UpdateController* update_controller,
        std::wstring version_text);
    void show(const smk::core::AppSettings& settings);
    // 同步快捷开关的已提交差异，保留窗口里未被设置轮盘改动的草稿。
    void synchronize_quick_settings(const smk::core::AppSettings& previous, const smk::core::AppSettings& current);
    void detach_update_controller() noexcept;
    // 每次按中键时取一次外观快照。关闭设置即取消未保存预览。
    [[nodiscard]] std::optional<smk::core::WheelAppearance> wheel_preview() const noexcept;

private:
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK page_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK preview_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK page_subclass_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR subclass_id, DWORD_PTR context);
    static LRESULT CALLBACK switch_subclass_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR subclass_id, DWORD_PTR context);
    static LRESULT CALLBACK radio_subclass_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR subclass_id, DWORD_PTR context);
    static LRESULT CALLBACK slider_subclass_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR subclass_id, DWORD_PTR context);
    static LRESULT CALLBACK edit_subclass_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR subclass_id, DWORD_PTR context);
    static LRESULT CALLBACK combo_subclass_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR subclass_id, DWORD_PTR context);
    static LRESULT CALLBACK button_subclass_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR subclass_id, DWORD_PTR context);

    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_page_message(HWND page, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_preview_message(UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT hit_test_nonclient(POINT screen_point) const;

    void create_controls();
    void create_basic_page();
    void create_wheel_page();
    void create_about_page();
    void recreate_font();
    void refresh_dpi_metrics();
    void apply_font(HWND parent);
    void layout();
    void reposition_page_controls(int page_index);
    void redraw_page_controls(int page_index, bool update_now = false);
    void redraw_visible_controls();
    void invalidate_chrome_item(int item);
    void select_tab(int index);
    void scroll_page(int index, double delta);
    bool wheel_scroll(double delta, bool notes, bool smooth); // 累积普通滚轮目标，精细输入直接跟手。
    void arm_scroll_frame();
    void advance_scroll(bool finish);
    void stop_scroll() noexcept;
    void update_drag_frame(); // 拖动时即使消息队列繁忙也定期提交。
    [[nodiscard]] double page_content_height(int index) const;

    void load_controls();
    void load_quick_settings_controls();
    void save_controls();
    void select_sector_count(int count);
    [[nodiscard]] int selected_sector_count() const;
    void update_value_labels(HWND changed = nullptr);
    void write_toggle(HWND toggle, bool checked); // 开关变化直接同步到配置草稿
    void set_switch_value(HWND toggle, bool checked);
    void update_text_cleaning_controls(); // 同步清洗父子开关的选中、可用状态。
    void animate_switch(HWND toggle);
    void advance_switch_animations();
    void draw_owner_control(const DRAWITEMSTRUCT& item);
    void draw_switch(const DRAWITEMSTRUCT& item);
    void draw_button(const DRAWITEMSTRUCT& item);
    void draw_radio(const DRAWITEMSTRUCT& item);
    void draw_combo(const DRAWITEMSTRUCT& item);
    void draw_combo_box(HWND combo, HDC dc, const RECT& bounds);
    void draw_value_panel(const DRAWITEMSTRUCT& item);
    void draw_slider(HWND slider, HDC dc, const RECT& bounds);

    void save_current_slot();
    void load_slot(int index);
    void update_slot_editor();
    void update_shortcut_icon(const std::wstring& path);
    void begin_or_clear_hotkey();
    bool start_hotkey_recording();
    void cancel_hotkey_recording();
    void finish_hotkey_recording();
    void record_hotkey(WPARAM key, LPARAM key_data);
    void choose_shortcut();
    void accept_shortcut_path(const std::wstring& path);
    void discard_managed_shortcut_candidates() noexcept;
    void start_shortcut_drop_handoff();
    void poll_shortcut_drop_handoff();
    void apply_update_state(const smk::updater::UpdateViewState& state);
    void refresh_update_controls();
    [[nodiscard]] AboutUpdatePresentation about_update_presentation() const noexcept;
    [[nodiscard]] std::wstring release_notes_text() const;
    void update_release_notes_metrics(const AboutPageLayout& layout);
    bool scroll_release_notes(double delta);

    void paint_window();
    void paint_page(HWND page, int page_index);
    void paint_basic_page(ID2D1RenderTarget* target, const BasicPageLayout& layout, double scroll);
    void paint_wheel_page(ID2D1RenderTarget* target, const WheelPageLayout& layout, double scroll);
    void paint_about_page(ID2D1RenderTarget* target, const AboutPageLayout& layout, double scroll);
    void update_preview_visual_layout();
    void paint_preview(HDC dc, RECT bounds);
    // 每页内容的离屏画布。原生控件只提供交互、键盘、辅助功能和活动编辑框。
    struct Surface {
        HDC dc{}; // 离屏设备上下文
        HBITMAP bitmap{}; // 画布位图
        HGDIOBJ previous{}; // 归还上下文前恢复的原始对象
        int width{}, height{}; // 画布物理像素尺寸
        Surface() = default;
        Surface(const Surface&) = delete;
        Surface& operator=(const Surface&) = delete;
        ~Surface();
        bool resize(HDC reference, int w, int h);
        void reset() noexcept;
    };
    static LRESULT CALLBACK input_proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    void refresh_control(HWND control);
    void invalidate_page(int index, const RECT* content = nullptr);
    void align_input_layer(int index);
    void close_popups();
    void step_focus(bool backwards);
    void schedule_recovery();
    void draw_content(HWND page, int index, RECT damage);
    void refresh_icons();
    void cancel_handoff();
    void commit_slider(HWND slider);
    void sync_slot_binding();
    void paint_input_control(HWND control, HDC dc, RECT box);
    void end_interaction();
    void paint_caption_icon(HDC dc);
    bool ensure_render_resources();
    bool begin_dc_draw(HDC dc, const RECT& bounds, ID2D1DCRenderTarget** target);
    void end_dc_draw();
    void discard_render_resources();

    HINSTANCE instance_ = nullptr;
    HWND window_ = nullptr;
    HWND tab_ = nullptr;
    std::array<HWND, 3> tab_buttons_{};
    std::array<HWND, 3> pages_{};
    HWND save_button_ = nullptr;
    HWND close_button_ = nullptr;
    HFONT font_ = nullptr;
    HBRUSH background_brush_gdi_ = nullptr;
    HBRUSH card_brush_gdi_ = nullptr;
    HBRUSH control_brush_gdi_ = nullptr;
    UINT dpi_ = 96;
    SettingsChromeLayout chrome_{};
    struct PageView { // 页面布局快照
        double content_height{}; // 当前布局的逻辑内容高度
        unsigned long long layout_revision{}; // 每次换布局更新，普通滚动不变
        bool needs_layout = true; // 隐藏页推迟排版
    };
    std::array<PageView,3> views_{}; // 各页布局状态
    std::array<HWND,3> input_layers_{}; // 透明输入层，每帧最多移动一个窗口
    std::array<double, 3> page_scroll_{}; // 按页保存的逻辑滚动距离
    struct ScrollMotion {
        double from{}, target{}; // 当前滚动段起点和目标，逻辑像素。
        double start_ms{}, last_ms{}; // 动画起点和最近采样的单调时钟毫秒数。
        bool active{}, notes{}; // 是否正在滚动、是否滚动内层日志。
    } motion_;
    HANDLE scroll_timer_{}; // 高精度单次计时器，无常驻专用线程。
    PTP_WAIT scroll_wait_{}; // 线程池只等待计时事件并投递一次刷新。
    UINT_PTR scroll_generation_{}; // 取消、切页或关闭后丢弃旧帧。
    double last_drag_frame_ms_{}; // 上一次拖动提交的时刻。
    std::array<Surface, 8> combo_rows_; // 两个固定列表的两种选项和两种高亮状态。
    Surface content_, frame_; // 滚动内容缓存与单帧提交缓冲
    int painted_page_ = -1; // 内容缓存当前所属页
    RECT damage_{}; // 内容坐标系内待重绘区域
    bool full_damage_ = true; // 整页缓存失效
    BasicPageLayout basic_layout_{}; // 基础页内容布局
    WheelPageLayout wheel_layout_{}; // 轮盘页内容布局
    AboutPageLayout about_layout_{}; // 关于页内容布局
    bool painting_ = false, draw_failed_ = false; // 绘制重入保护和提交标志
    int retry_count_ = 0; // 当前连续重试次数
    bool retry_queued_ = false; // 已安排设备重试
    bool render_suspended_ = false; // 持续失败时退回系统文字提示
    double last_present_ms_ = 0; // 最近一次成功提交的单调时钟毫秒数。
    unsigned scroll_requests_ = 0, merged_scrolls_ = 0; // 等待提交的滚动次数及本采样段合并数。
    ULONGLONG last_paint_sample_ = 0; // 限制页面性能日志频率
    friend struct SettingsCanvasProbe; // 仅供离屏渲染故障测试访问
    HWND hovered_ = nullptr, dragging_slider_ = nullptr; // 悬停目标和正在拖动的数值滑块
    int dragging_page_ = -1; // 当前拖动的页面滚动条
    double drag_offset_ = 0; // 滚动条抓取位置
    double slider_offset_ = 0; // 数值滑块抓取位置
    int edit_height_ = 0; // 当前字体度量
    HICON caption_icon_ = nullptr; // 按当前缩放加载的标题图标
    std::uintptr_t icon_generation_ = 1; // 图标请求代次
    std::uintptr_t session_ = 0, handoff_session_ = 0; // 当前显示会话和辅助拖放发起会话
    int handoff_slot_ = -1; // 辅助拖放发起槽位
    bool browser_slot_ = false; // 当前快捷方式解析为浏览器
    bool preparing_ = false; // 显示及重新装载期间暂缓布局
    smk::updater::UpdateMailbox update_mailbox_{}; // 更新状态合并队列
    Microsoft::WRL::ComPtr<IDWriteTextLayout> notes_layout_; // 仅宽度、内容变化时重排
    double notes_width_ = 0.0; // 已排版的日志宽度
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> switch_track_; // 开关轨道画刷
    std::array<Microsoft::WRL::ComPtr<ID2D1PathGeometry>, 20> preview_paths_{}; // 内外扇区路径缓存
    std::array<double,4> preview_key_{}; // 半径、死区、扇区数、间隔
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> selection_fill_; // 选中扇区渐变
    std::array<Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>,5> preview_brushes_{}; // 预览常用画刷
    int active_tab_ = 0;
    int hovered_chrome_item_ = -1;
    bool tracking_mouse_ = false;
    bool six_sectors_selected_ = true; // 六扇区单选状态。
    bool eight_sectors_selected_ = false; // 八扇区单选状态。

    HWND six_sectors_ = nullptr; // 六扇区单选控件。
    HWND eight_sectors_ = nullptr; // 八扇区单选控件。
    HWND radius_ = nullptr;
    HWND radius_value_ = nullptr;
    HWND dead_zone_ = nullptr;
    HWND dead_zone_value_ = nullptr;
    HWND opacity_ = nullptr;
    HWND opacity_value_ = nullptr;
    HWND quick_copy_ = nullptr;
    HWND capture_images_ = nullptr;
    HWND clean_spreadsheet_text_ = nullptr;
    HWND clean_line_breaks_ = nullptr; // 换行清洗子开关。
    HWND auto_start_ = nullptr;
    HWND administrator_ = nullptr;
    HWND admin_status_ = nullptr;

    HWND extended_enabled_ = nullptr;
    HWND breakout_ = nullptr;
    HWND breakout_value_ = nullptr;
    HWND preview_ = nullptr;
    HWND slot_title_ = nullptr;
    HWND slot_mode_ = nullptr;
    HWND slot_name_ = nullptr;
    HWND slot_action_ = nullptr;
    HWND slot_value_ = nullptr;
    HWND slot_behavior_label_ = nullptr;
    HWND slot_behavior_ = nullptr;
    HWND browser_url_label_ = nullptr;
    HWND browser_url_ = nullptr;

    HWND about_check_update_ = nullptr;
    HWND about_install_update_ = nullptr;
    HWND about_pause_resume_ = nullptr;
    HWND about_background_ = nullptr;
    HWND about_switch_node_ = nullptr;
    HWND about_cancel_ = nullptr;
    HWND about_acceleration_ = nullptr;
    HWND repository_link_ = nullptr;

    int selected_slot_ = 0;
    bool loading_ = false;
    smk::windows::HotkeyRecordingSession hotkey_recorder_;
    smk::windows::HotkeyCaptureHook hotkey_capture_;
    std::wstring hotkey_recording_error_;
    std::wstring pending_handoff_id_;
    ULONGLONG handoff_deadline_ = 0;
    smk::windows::ShortcutDropRegistration shortcut_drop_;
    smk::windows::ManagedShortcutStore managed_shortcuts_;
    std::vector<std::wstring> managed_shortcut_candidates_;
    smk::windows::ShortcutDropVisualState shortcut_drop_state_ =
        smk::windows::ShortcutDropVisualState::idle;
    HICON slot_icon_handle_ = nullptr; // 当前编辑槽位的图标副本
    std::array<HICON, smk::core::kExtendedSlotCount> preview_slot_icons_{};
    struct SwitchAnimation {
        HWND control = nullptr;
        double value = 0.0;
        double from = 0.0;
        double to = 0.0;
        ULONGLONG started_at = 0;
        bool active = false;
    };
    std::array<SwitchAnimation, 8> switch_animations_{};
    smk::core::AppSettings settings_{}; // 仅由用户操作修改的设置草稿
    smk::core::AppSettings committed_settings_{}; // 最近已保存配置及快捷设置合并结果
    smk::core::ExtendedWheelVisualLayout preview_visual_layout_{};
    smk::core::VisualPoint preview_surface_center_{};
    double preview_scale_ = 1.0;
    SaveCallback save_{};
    smk::updater::UpdateController* update_controller_ = nullptr;
    smk::updater::UpdateViewState update_state_{};
    std::wstring version_text_ = L"2.2.0";
    double release_notes_scroll_ = 0.0;
    double release_notes_extent_ = 0.0;
    bool release_notes_dragging_ = false;
    double release_notes_drag_offset_ = 0.0;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> dc_target_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> body_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> small_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> section_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> title_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> hero_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> preview_format_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> background_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> top_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> card_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> control_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> border_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accent_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> glow_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> text_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> secondary_text_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> red_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> disabled_brush_;
};

} // namespace smk::ui
