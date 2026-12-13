#pragma once

#include <windows.h>

namespace smk::ui {

// 自绘设置控件的 UI Automation（界面自动化）入口。未处理则交还系统窗口过程。
[[nodiscard]] LRESULT settings_accessibility(HWND control, WPARAM wparam, LPARAM lparam) noexcept;

} // namespace smk::ui
