#pragma once

#include "core/ClipboardNativePayload.h"

#include <windows.h>
#include <objidl.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stop_token>

namespace smk::windows {

struct NativeClipboardCaptureLimits {
    std::size_t max_format_bytes = 32U * 1024U * 1024U; // 单项格式数据大小上限。
    std::size_t max_total_bytes = 64U * 1024U * 1024U; // 单次捕获的数据总大小上限。
    std::size_t max_formats = 32; // 最多保留的格式和介质组合数。
    std::size_t max_enumerated_formats = 128; // 最多检查的来源枚举项数。
    std::uint32_t max_duration_ms = 300; // 停止发起后续读取的时间预算，单位毫秒。
    std::stop_token cancellation; // 请求作废后停止后续介质的取数和复制。
};

[[nodiscard]] std::shared_ptr<const core::ClipboardNativePayload> capture_native_image_payload(
    IDataObject* source, const NativeClipboardCaptureLimits& limits = {});

[[nodiscard]] Microsoft::WRL::ComPtr<IDataObject> create_native_image_data_object(
    std::shared_ptr<const core::ClipboardNativePayload> payload, IDataObject* image_fallback);

} // namespace smk::windows
