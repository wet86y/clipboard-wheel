#pragma once

#include "core/ClipboardEntry.h"
#include "core/PastePolicy.h"

#include <windows.h>
#include <objidl.h>
#include <wrl/client.h>

#include <cstdint>
#include <optional>
#include <string>
#include <stop_token>
#include <vector>

namespace smk::windows {

struct ImageClipboardPayload {
    static constexpr std::size_t kMaxEncodedBytes = 32U * 1024U * 1024U;
    static constexpr std::uint64_t kMaxPixels = 64'000'000ULL;
    static constexpr UINT kPreviewMaxEdge = 360;

    std::vector<std::uint8_t> png;
    std::vector<std::uint8_t> preview_png;
    UINT width = 0;
    UINT height = 0;
    std::wstring sha256;

    [[nodiscard]] bool valid() const noexcept { return !png.empty() && width > 0 && height > 0; }
};

struct ImageReadDiagnostics {
    bool image_format_available = false; // 来源声明或成功返回了可供尝试的图片格式。
    bool retryable_failure = false; // 本次读取出现了可进行有限重试的暂时错误。
    HRESULT last_result = S_OK; // 最后一次有诊断价值的失败码，无失败时为 S_OK（成功）。
};

[[nodiscard]] bool is_retryable_clipboard_error(HRESULT result) noexcept;
[[nodiscard]] std::optional<ImageClipboardPayload> read_image_payload(
    IDataObject* data, ImageReadDiagnostics* diagnostics = nullptr,
    std::stop_token cancellation = {});
[[nodiscard]] std::optional<ImageClipboardPayload> normalize_png_payload(const std::vector<std::uint8_t>& png);
[[nodiscard]] std::optional<ImageClipboardPayload> normalize_bgra_payload(
    UINT width, UINT height, const std::vector<std::uint8_t>& pixels);
[[nodiscard]] Microsoft::WRL::ComPtr<IDataObject> create_image_data_object(const ImageClipboardPayload& payload);
[[nodiscard]] Microsoft::WRL::ComPtr<IDataObject> create_clipboard_data_object(
    const smk::core::ClipboardEntry& entry, smk::core::PasteMode mode,
    std::optional<smk::core::ClipboardText> plain_text_override = std::nullopt);

} // namespace smk::windows
