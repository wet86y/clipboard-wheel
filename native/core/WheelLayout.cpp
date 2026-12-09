#include "core/WheelLayout.h"
#include "core/WheelInteraction.h"

namespace smk::core {

std::wstring normalize_shape(const std::wstring&) {
    return L"circle"; // 旧矩形和其他形状配置统一迁回圆形轮盘。
}

int normalize_sector_count(const std::wstring&, int requested) noexcept {
    return requested > 7 ? 8 : 6; // 旧四扇区迁为六扇区，等距时取六扇区。
}

int sector_index_from_point(
    const std::wstring& shape,
    int sector_count,
    double,
    double dead_zone,
    double dx,
    double dy,
    int previous_index) noexcept {
    return hit_test_circle(normalize_sector_count(shape, sector_count), dead_zone, dx, dy, previous_index);
}

} // namespace smk::core
