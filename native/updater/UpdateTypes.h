#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace smk::updater {

enum class UpdateState {
    disabled,
    idle,
    checking,
    available,
    downloading,
    paused,
    completed,
    failed,
    cancelled,
    launching
};

// 失败阶段决定下一步操作，不能仅根据是否有版本号判断。
enum class UpdateFailureStage { none, check, download, install }; // 无、检查、下载、安装

// 更新说明由同一次检查的进度、暂停、恢复及完成通知共享，不随进度重复复制。
class SharedUpdateNotes final {
public:
    SharedUpdateNotes() = default;
    SharedUpdateNotes(std::wstring text) : text_(std::make_shared<const std::wstring>(std::move(text))) {}
    SharedUpdateNotes(const wchar_t* text) : SharedUpdateNotes(std::wstring(text)) {}
    [[nodiscard]] const std::wstring& get() const noexcept {
        static const std::wstring empty_text;
        return text_ ? *text_ : empty_text;
    }
    operator const std::wstring&() const noexcept { return get(); }
    [[nodiscard]] bool empty() const noexcept { return get().empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return get().size(); }
    [[nodiscard]] const wchar_t* c_str() const noexcept { return get().c_str(); }
    [[nodiscard]] bool operator==(const SharedUpdateNotes& other) const noexcept {
        return text_ == other.text_ || get() == other.get();
    }
private:
    std::shared_ptr<const std::wstring> text_; // 不可变日志正文。
};

struct UpdateViewState {
    UpdateState state{UpdateState::disabled};
    std::wstring version;
    SharedUpdateNotes release_notes; // 按版本共享的更新日志。
    std::wstring status;
    std::wstring node;
    std::uint64_t received{};
    std::uint64_t total{};
    double bytes_per_second{};
    int connections{1};
    bool parallel_fallback{};
    bool acceleration{true};
    bool background{};
    UpdateFailureStage failure_stage{}; // 最近一次失败所在阶段。
    std::uint64_t check_generation{}; // 当前检查任务代次。
    std::uint64_t download_generation{}; // 当前下载任务代次，零表示尚未开始。
    std::uint64_t revision{}; // 宿主状态修订号，零表示无版本的兼容来源。
};

// 窗口仅接收一次唤醒，载荷由队列拥有。合并同任务内连续的进度，保留状态边界。
class UpdateMailbox final {
public:
    template<typename Wake>
    void push(const UpdateViewState& value, Wake&& wake) {
        std::scoped_lock lock(mutex_);
        if (closed_ || (value.revision && value.revision <= revision_)) return;
        if (!pending_.empty() && same_progress(pending_.back(), value))
            pending_.back() = value;
        else
            pending_.push_back(value);
        if (value.revision) revision_ = value.revision;
        // 投递函数只能异步通知。投递失败保留载荷，下次通知再次尝试唤醒。
        if (!posted_) posted_ = static_cast<bool>(wake());
    }

    [[nodiscard]] std::vector<UpdateViewState> take() {
        std::scoped_lock lock(mutex_);
        posted_ = false;
        return std::exchange(pending_, {});
    }

    void close() noexcept {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        pending_.clear();
    }

private:
    static bool same_progress(const UpdateViewState& a, const UpdateViewState& b) noexcept {
        return a.state == UpdateState::downloading && b.state == a.state
            && a.check_generation == b.check_generation && a.download_generation == b.download_generation
            && a.version == b.version && a.background == b.background && a.acceleration == b.acceleration;
    }
    std::mutex mutex_; // 保护窗口和下载线程共享的通知队列。
    std::vector<UpdateViewState> pending_; // 待消费的状态序列。
    std::uint64_t revision_{}; // 已收取的最大修订号。
    bool posted_{}; // 已经投递窗口唤醒消息。
    bool closed_{}; // 停止接收迟到通知。
};

class UpdateController {
public:
    using Observer = std::function<void(const UpdateViewState&)>;
    virtual ~UpdateController() = default;
    virtual void set_observer(Observer observer) = 0;
    virtual UpdateViewState state() const = 0;
    virtual void check() = 0;
    // 仅启动本次下载，旧测试控制器沿用原有入口。
    virtual void start_download(bool /*acceleration*/) { download_or_resume(); }
    virtual void download_or_resume() = 0;
    virtual void pause() = 0;
    virtual void continue_in_background() = 0;
    virtual void cancel() = 0;
    virtual void set_acceleration(bool enabled) = 0;
    virtual void next_node() = 0;
    virtual bool install() = 0;
    virtual void settings_closed() = 0;
};

} // namespace smk::updater
