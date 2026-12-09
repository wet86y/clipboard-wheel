#pragma once

#include "core/Settings.h"

#include <filesystem>
#include <functional>
#include <string>

namespace smk::windows {

class SettingsStore final {
public:
    SettingsStore();
    explicit SettingsStore(std::filesystem::path directory,
        std::filesystem::path legacy_directory = {});

    [[nodiscard]] smk::core::AppSettings load();
    // 提交条件在临时文件写完、替换正式配置之前核对，取消时保留原文件。
    [[nodiscard]] bool save(const smk::core::AppSettings& settings, std::wstring& error,
        const std::function<bool()>& may_commit = {}) const;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path directory_;
    std::filesystem::path path_;
    std::filesystem::path legacy_path_;
};

} // namespace smk::windows
