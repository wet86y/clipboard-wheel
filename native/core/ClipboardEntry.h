#pragma once

#include "core/ClipboardNativePayload.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <utility>
#include <string_view>

namespace smk::core {

// 共享的只读文本。赋值替换本地引用，不会修改已交给轮盘或粘贴事务的快照。
class ClipboardText final {
public:
    ClipboardText() = default;
    ClipboardText(std::wstring value) {
        if (!value.empty()) value_ = std::make_shared<const std::wstring>(std::move(value));
    }
    ClipboardText(const wchar_t* value) : ClipboardText(std::wstring(value)) {}
    [[nodiscard]] const std::shared_ptr<const std::wstring>& storage() const noexcept { return value_; }
    [[nodiscard]] const std::wstring& str() const noexcept {
        static const std::wstring empty;
        return value_ ? *value_ : empty;
    }
    [[nodiscard]] operator std::wstring_view() const noexcept { return str(); }
    [[nodiscard]] bool empty() const noexcept { return !value_; }
    [[nodiscard]] std::size_t size() const noexcept { return str().size(); }
    [[nodiscard]] const wchar_t* c_str() const noexcept { return str().c_str(); }
    void clear() noexcept { value_.reset(); }
    friend bool operator==(const ClipboardText& left, const ClipboardText& right) noexcept {
        return left.value_ == right.value_ || left.str() == right.str();
    }
private:
    std::shared_ptr<const std::wstring> value_; // 由所有同内容引用共同持有。
};

// 剪贴板载荷。每种格式独立共享，支持制表符文本与纯文本复用同一块存储。
struct ClipboardPayload {
    ClipboardText display_text; // 预览回退文字。
    ClipboardText plain_text;   // 原始纯文本。
    ClipboardText html_text;    // 网页格式。
    ClipboardText rtf_text;     // 富文本格式。
    ClipboardText csv_text;     // 逗号分隔表格。
    ClipboardText tsv_text;     // 制表符分隔表格。
    std::shared_ptr<const std::vector<std::uint8_t>> image_png_bytes;
    std::shared_ptr<const std::vector<std::uint8_t>> preview_image_png_bytes;
    // 原始图片对象格式的独立快照；轮盘预览仍使用 PNG（便携式网络图形）。
    std::shared_ptr<const ClipboardNativePayload> native_image_payload;
};

struct ClipboardEntry : ClipboardPayload {
    std::wstring id;
    std::chrono::system_clock::time_point created_at = std::chrono::system_clock::now();
    std::wstring source_process_name;
    // 捕获图片时的系统剪贴板序列号；为零表示历史导入或无法验证来源。
    std::uint32_t source_clipboard_sequence = 0;
    std::wstring image_hash;
    std::uint32_t image_width = 0;
    std::uint32_t image_height = 0;
    std::wstring preferred_paste_mode = L"smart";
    bool normalized_image = false; // 已通过全尺寸像素预算及内部无损编码验证。
    bool is_image_content = false;
    bool looks_like_spreadsheet = false;
    bool looks_like_single_cell = false;
    bool is_quick_copy = false;
    bool is_locked = false;

    [[nodiscard]] bool has_image() const noexcept { return image_png_bytes && !image_png_bytes->empty(); }
    [[nodiscard]] bool has_native_image_payload() const noexcept {
        return native_image_payload && !native_image_payload->formats.empty();
    }
    [[nodiscard]] bool has_image_preview() const noexcept {
        return preview_image_png_bytes && !preview_image_png_bytes->empty();
    }
    [[nodiscard]] const std::vector<std::uint8_t>& image_bytes() const noexcept {
        static const std::vector<std::uint8_t> empty;
        return image_png_bytes ? *image_png_bytes : empty;
    }
    [[nodiscard]] const std::vector<std::uint8_t>& preview_image_bytes() const noexcept {
        static const std::vector<std::uint8_t> empty;
        return preview_image_png_bytes ? *preview_image_png_bytes : empty;
    }
    [[nodiscard]] bool has_formatted_payload() const noexcept {
        return !html_text.empty() || !rtf_text.empty();
    }
};

} // namespace smk::core
