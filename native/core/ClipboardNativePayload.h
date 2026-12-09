#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace smk::core {

struct ClipboardNativeFormat {
    std::uint32_t format_id = 0; // 捕获时系统分配的剪贴板格式编号。
    std::wstring format_name; // 注册格式名，供回放时重新取得格式编号。
    std::uint32_t aspect = 0; // 数据视图，对应 Windows FORMATETC.dwAspect。
    std::int32_t index = -1; // 格式子项索引，对应 Windows FORMATETC.lindex。
    std::uint32_t medium = 0; // 传输介质，对应 Windows TYMED 枚举值。
    std::int32_t mapping_mode = 0; // 传统 Windows 图元的坐标映射模式。
    std::int32_t x_extent = 0; // 传统 Windows 图元的水平范围。
    std::int32_t y_extent = 0; // 传统 Windows 图元的垂直范围。
    std::vector<std::uint8_t> bytes; // 独立拥有的格式数据，不包含源介质句柄。
};

struct ClipboardNativePayload {
    std::vector<ClipboardNativeFormat> formats; // 保留来源枚举顺序的可回放格式列表。
    std::wstring sha256; // 原始格式元数据和数据字节的 SHA-256 摘要。
    std::size_t total_bytes = 0; // 所有已保存格式的数据字节数。
};

} // namespace smk::core
