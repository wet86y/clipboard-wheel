#pragma once

#include "core/ClipboardEntry.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace smk::core {

class ClipboardHistory final {
public:
    explicit ClipboardHistory(std::size_t capacity = 8);

    void add_or_promote(ClipboardEntry entry);
    void import_backfill(ClipboardEntry entry);
    bool toggle_lock(const std::wstring& id);
    void clear();
    void clear_unlocked();
    // 统计各格式实际共享的有效字节；超预算时由宿主释放可再生缓存，绝不提前丢弃历史。
    static constexpr std::size_t kSoftBudget = 256ULL * 1024 * 1024;
    [[nodiscard]] std::size_t payload_bytes() const;
    [[nodiscard]] bool over_soft_budget() const { return payload_bytes() > kSoftBudget; }
    [[nodiscard]] std::uint64_t clear_generation() const noexcept { return clear_generation_; }
    void cancel_image_import() noexcept { ++image_import_generation_; } // 关闭捕图后阻止旧图片补入。
    [[nodiscard]] std::uint64_t image_import_generation() const noexcept { return image_import_generation_; }

    [[nodiscard]] const std::vector<ClipboardEntry>& entries() const noexcept { return entries_; }
    [[nodiscard]] std::vector<ClipboardEntry> snapshot_for_wheel(std::size_t visible_capacity) const;

private:
    [[nodiscard]] static bool same_payload(const ClipboardEntry& left, const ClipboardEntry& right) noexcept;
    std::uint64_t clear_generation_ = 0; // 在途捕获和系统历史导入的清空屏障。

    std::uint64_t image_import_generation_ = 0; // 系统历史图片补入代次。
    std::size_t capacity_;
    std::vector<ClipboardEntry> entries_;
};

} // namespace smk::core
