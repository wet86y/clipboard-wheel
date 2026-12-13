#pragma once

#include "updater/UpdateTypes.h"

#include <DesktopUpdateKit/UpdateKit.h>
#include <windows.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace smk::updater {

enum class ExecutableNameNormalizationResult {
    unchanged,
    relaunch_started,
    failed,
};

std::optional<std::filesystem::path> canonical_executable_target(
    const std::filesystem::path& executable, const std::wstring& canonical_file_name);
ExecutableNameNormalizationResult normalize_executable_name(
    HINSTANCE instance, const std::filesystem::path& executable,
    const std::wstring& canonical_file_name, std::wstring& error);

class NativeUpdateCoordinator final : public UpdateController {
public:
    using ExitCallback = std::function<void()>;

    NativeUpdateCoordinator(HINSTANCE instance, std::filesystem::path executable,
        desktop_update_kit::ClientOptions client_options,
        bool acceleration, bool ui_enabled, ExitCallback exit_callback,
        std::shared_ptr<desktop_update_kit::HttpTransport> transport = {}); // 生产用默认传输，离线测试注入内存传输。
    ~NativeUpdateCoordinator() override;

    void set_observer(Observer observer) override;
    UpdateViewState state() const override;
    void check() override;
    void start_download(bool acceleration) override; // 新下载使用草稿加速值，不修改默认值。
    void download_or_resume() override;
    void pause() override;
    void continue_in_background() override;
    void cancel() override;
    void set_acceleration(bool enabled) override;
    void next_node() override;
    bool install() override;
    void settings_closed() override;

    bool shutdown(DWORD timeout_ms);
    [[nodiscard]] bool ui_enabled() const noexcept { return ui_enabled_; }

private:
    struct ObserverSlot {
        std::recursive_mutex mutex;
        Observer observer;
        bool active{true};
    };

    static void deactivate_observer(const std::shared_ptr<ObserverSlot>& slot) noexcept;
    void apply_snapshot(std::uint64_t generation); // 仅接受当前下载代次的通知。
    bool transition(const std::function<bool(UpdateViewState&)>& edit); // 锁内检查和修改，按提交顺序通知窗口。
    void finish_check(std::uint64_t generation, std::optional<desktop_update_kit::Release> release,
        std::wstring error); // 检查任务完成或失败。
    void signal_check_finished() noexcept; // 允许关闭阶段回收检查线程。
    std::vector<std::byte> updater_stub() const;
    static std::wstring widen(const std::string& text);

    HINSTANCE instance_{};
    std::filesystem::path executable_;
    bool ui_enabled_{};
    ExitCallback exit_callback_;
    desktop_update_kit::UpdateClient client_;
    desktop_update_kit::DownloadSession session_;
    std::jthread check_thread_;
    mutable std::mutex mutex_;
    std::recursive_mutex delivery_mutex_; // 串行化状态发布，回调时不持有状态锁。
    std::condition_variable check_finished_signal_;
    bool check_finished_{true};
    UpdateViewState state_;
    std::shared_ptr<ObserverSlot> observer_slot_;
    std::optional<desktop_update_kit::Release> release_;
    bool default_acceleration_{true}; // 已保存的默认偏好，独立于活动下载。
    std::uint64_t next_download_generation_{}; // 单调分配下载代次，重试也使用新代次。
    bool shutting_down_{};
    bool installation_started_{};
};

} // namespace smk::updater
