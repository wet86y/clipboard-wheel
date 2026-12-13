#include "updater/NativeUpdateCoordinator.h"

#include "platform/windows/DiagnosticLog.h"

#include <format>
#include <limits>
#include <utility>

namespace smk::updater {
namespace {
constexpr int kUpdaterStubResource = 201;

std::vector<std::byte> load_updater_stub(HINSTANCE instance) {
    HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(kUpdaterStubResource), RT_RCDATA);
    if (!resource) return {};
    HGLOBAL loaded = LoadResource(instance, resource);
    if (!loaded) return {};
    const DWORD size = SizeofResource(instance, resource);
    const auto* bytes = static_cast<const std::byte*>(LockResource(loaded));
    return bytes && size ? std::vector<std::byte>(bytes, bytes + size) : std::vector<std::byte>{};
}

std::wstring widen_utf8(const std::string& text) {
    if (text.empty()) return {};
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(std::max(0, count)), L'\0');
    if (count) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), count);
    return result;
}

std::wstring format_bytes(double value) {
    constexpr const wchar_t* units[]{L"B", L"KiB", L"MiB", L"GiB"};
    std::size_t unit{};
    while (value >= 1024.0 && unit + 1 < std::size(units)) { value /= 1024.0; ++unit; }
    return std::format(L"{:.1f} {}", value, units[unit]);
}
}

std::optional<std::filesystem::path> canonical_executable_target(
    const std::filesystem::path& executable, const std::wstring& canonical_file_name) {
    if (!executable.is_absolute() || canonical_file_name.empty()) return {};
    const std::filesystem::path canonical(canonical_file_name);
    if (canonical.has_parent_path() || canonical.filename() != canonical
        || _wcsicmp(canonical.extension().c_str(), L".exe") != 0
        || _wcsicmp(executable.filename().c_str(), canonical_file_name.c_str()) == 0) return {};
    return executable.parent_path() / canonical;
}

ExecutableNameNormalizationResult normalize_executable_name(
    HINSTANCE instance, const std::filesystem::path& executable,
    const std::wstring& canonical_file_name, std::wstring& error) {
    try {
        const auto target = canonical_executable_target(executable, canonical_file_name);
        if (!target) return ExecutableNameNormalizationResult::unchanged;
        const auto stub = load_updater_stub(instance);
        if (stub.empty()) {
            error = L"内嵌更新替换组件不可用。";
            return ExecutableNameNormalizationResult::failed;
        }
        const auto result = desktop_update_kit::launch_rename(
            stub, executable, *target, static_cast<int>(GetCurrentProcessId()));
        if (!result.started) {
            error = widen_utf8(result.error);
            return ExecutableNameNormalizationResult::failed;
        }
        return ExecutableNameNormalizationResult::relaunch_started;
    } catch (const std::exception& exception) {
        error = widen_utf8(exception.what());
        return ExecutableNameNormalizationResult::failed;
    } catch (...) {
        error = L"无法恢复程序文件名。";
        return ExecutableNameNormalizationResult::failed;
    }
}

NativeUpdateCoordinator::NativeUpdateCoordinator(HINSTANCE instance, std::filesystem::path executable,
    desktop_update_kit::ClientOptions client_options, bool acceleration,
    bool ui_enabled, ExitCallback exit_callback, std::shared_ptr<desktop_update_kit::HttpTransport> transport)
    : instance_(instance), executable_(std::move(executable)), ui_enabled_(ui_enabled),
      exit_callback_(std::move(exit_callback)),
      client_(std::move(client_options), std::move(transport)),
      session_(client_), default_acceleration_(acceleration) {
    state_.revision = 1;
    state_.state = ui_enabled_ ? UpdateState::idle : UpdateState::disabled;
    state_.acceleration = acceleration;
    state_.status = ui_enabled_ ? L"点击“检查更新”获取最新版本。" : L"原生更新能力验证中，正式 Release 暂未开放。";
}

NativeUpdateCoordinator::~NativeUpdateCoordinator() { (void)shutdown(INFINITE); }

void NativeUpdateCoordinator::set_observer(Observer observer) {
    std::scoped_lock order(delivery_mutex_);
    UpdateViewState current;
    auto replacement = observer ? std::make_shared<ObserverSlot>() : nullptr;
    if (replacement) replacement->observer = std::move(observer);
    std::shared_ptr<ObserverSlot> previous;
    {
        std::scoped_lock lock(mutex_);
        if (shutting_down_) return;
        previous = std::exchange(observer_slot_, replacement);
        current = state_;
    }
    deactivate_observer(previous);
    if (replacement) {
        std::scoped_lock lock(replacement->mutex);
        if (replacement->active && replacement->observer) replacement->observer(current);
    }
}

UpdateViewState NativeUpdateCoordinator::state() const { std::scoped_lock lock(mutex_); return state_; }

bool NativeUpdateCoordinator::transition(const std::function<bool(UpdateViewState&)>& edit) {
    // 检查结果、会话回调和设置保存共用这一个提交点，禁止用锁外的旧快照覆盖新字段。
    std::scoped_lock order(delivery_mutex_);
    std::shared_ptr<ObserverSlot> observer;
    UpdateViewState current;
    {
        std::scoped_lock lock(mutex_);
        if (shutting_down_) return false;
        current = state_;
        if (!edit(current)) return false;
        current.revision = state_.revision + 1;
        state_ = current;
        observer = observer_slot_;
    }
    if (observer) {
        std::scoped_lock lock(observer->mutex);
        if (observer->active && observer->observer) {
            try {
                observer->observer(current);
            } catch (...) {
                // 窗口观察者的异常不得终止检查或下载线程。
            }
        }
    }
    return true;
}

void NativeUpdateCoordinator::deactivate_observer(
    const std::shared_ptr<ObserverSlot>& slot) noexcept {
    if (!slot) return;
    std::scoped_lock lock(slot->mutex);
    slot->active = false;
    slot->observer = {};
}

void NativeUpdateCoordinator::check() {
    if (!ui_enabled_) return;
    std::uint64_t generation{};
    if (!transition([&](UpdateViewState& next) {
            if (next.state == UpdateState::checking || next.state == UpdateState::downloading ||
                next.state == UpdateState::paused || next.state == UpdateState::launching) return false;
            generation = next.check_generation + 1;
            next = {};
            next.check_generation = generation;
            next.acceleration = default_acceleration_;
            next.state = UpdateState::checking;
            next.status = L"正在检查更新…";
            release_.reset();
            return true;
        })) return;

    SMK_DIAGNOSTIC_EVENT("update.check.started", L"channel=update");
    try {
        if (check_thread_.joinable()) check_thread_.join();
        session_.set_changed_callback({});
        // 重新检查作废旧包；旧下载的完成通知也不能再改变本次检查的状态。
        if (session_.snapshot().state == desktop_update_kit::SessionState::completed)
            session_.discard_completed();
        {
            std::scoped_lock lock(mutex_);
            // 前一工作线程发布结果后仍有收尾操作。回收它之后才重置新代次的完成信号。
            if (shutting_down_) return;
            check_finished_ = false;
        }
        check_thread_ = std::jthread([this, generation](std::stop_token token) {
            try {
                auto release = client_.check_for_update(token);
                if (!token.stop_requested()) finish_check(generation, std::move(release), {});
            } catch (const std::exception& error) {
                if (!token.stop_requested()) finish_check(generation, {}, widen(error.what()));
            } catch (...) {
                if (!token.stop_requested()) finish_check(generation, {}, L"未知错误");
            }
            signal_check_finished();
        });
    } catch (...) {
        signal_check_finished();
        finish_check(generation, {}, L"无法启动检查任务");
    }
}

void NativeUpdateCoordinator::signal_check_finished() noexcept {
    {
        std::scoped_lock lock(mutex_);
        check_finished_ = true;
    }
    check_finished_signal_.notify_all();
}

void NativeUpdateCoordinator::finish_check(std::uint64_t generation,
    std::optional<desktop_update_kit::Release> release, std::wstring error) {
    transition([&](UpdateViewState& next) {
        if (next.check_generation != generation || next.state != UpdateState::checking) return false;
        if (!error.empty()) {
            next.state = UpdateState::failed;
            next.failure_stage = UpdateFailureStage::check;
            next.status = L"检查更新失败：" + error;
            SMK_DIAGNOSTIC_EVENT("update.check.failed", L"result=transport-or-contract-error");
        } else if (release) {
            next.state = UpdateState::available;
            next.version = widen(desktop_update_kit::format_version(release->version));
            next.release_notes = widen(release->notes);
            next.status = L"发现新版本 " + next.version + L"。确认说明后可开始下载。";
            SMK_DIAGNOSTIC_EVENT("update.check.completed", L"result=available");
        } else {
            next.state = UpdateState::idle;
            next.status = L"当前已是最新版本。";
            SMK_DIAGNOSTIC_EVENT("update.check.completed", L"result=current");
        }
        release_ = std::move(release);
        return true;
    });
}

void NativeUpdateCoordinator::start_download(bool acceleration) {
    std::optional<desktop_update_kit::Release> candidate;
    std::uint64_t generation{};
    if (!transition([&](UpdateViewState& next) {
            if (!release_ || (next.state != UpdateState::available && next.state != UpdateState::cancelled &&
                    !(next.state == UpdateState::failed && next.failure_stage == UpdateFailureStage::download)))
                return false;
            candidate = release_;
            generation = ++next_download_generation_;
            next.download_generation = generation;
            next.failure_stage = UpdateFailureStage::none;
            next.state = UpdateState::downloading;
            next.status = L"正在准备下载…";
            next.acceleration = acceleration;
            next.background = false;
            next.node.clear();
            next.total = next.received = 0;
            next.bytes_per_second = 0;
            next.connections = 1;
            next.parallel_fallback = false;
            return true;
        })) return;
    try {
        // 只有终态才能启动新下载。更换回调时共享库会等待上个回调退出。
        session_.set_changed_callback([this, generation](const desktop_update_kit::SessionSnapshot&) {
            apply_snapshot(generation);
        });
        if (session_.start(std::move(*candidate), acceleration)) return;
    } catch (...) {
        SMK_DIAGNOSTIC_EVENT("update.session.failed", L"stage=start");
    }
    transition([&](UpdateViewState& next) {
        if (next.download_generation != generation || next.state != UpdateState::downloading) return false;
        next.state = UpdateState::failed;
        next.failure_stage = UpdateFailureStage::download;
        next.status = L"无法启动下载，请重试。";
        return true;
    });
}

void NativeUpdateCoordinator::download_or_resume() {
    const auto current = state();
    if (current.state == UpdateState::paused) { (void)session_.resume(); return; }
    if (current.state == UpdateState::completed || current.failure_stage == UpdateFailureStage::install) {
        (void)install();
        return;
    }
    start_download(current.acceleration);
}

void NativeUpdateCoordinator::pause() { if (ui_enabled_) (void)session_.pause(); }
void NativeUpdateCoordinator::continue_in_background() { if (ui_enabled_) (void)session_.continue_in_background(); }
void NativeUpdateCoordinator::cancel() { if (ui_enabled_) (void)session_.cancel(); }

void NativeUpdateCoordinator::set_acceleration(bool enabled) {
    transition([&](UpdateViewState& next) {
        default_acceleration_ = enabled;
        // 已运行的下载、续传和安装继续绑定启动时的选择。
        if (next.download_generation || next.acceleration == enabled) return false;
        next.acceleration = enabled;
        return true;
    });
}

void NativeUpdateCoordinator::next_node() { if (ui_enabled_) (void)session_.next_accelerated_node(); }

bool NativeUpdateCoordinator::install() {
    if (!ui_enabled_) return false;
    const auto snapshot = session_.snapshot();
    std::uint64_t generation{};
    if (!transition([&](UpdateViewState& next) {
            if (!release_ || !next.download_generation || (next.state != UpdateState::completed &&
                    !(next.state == UpdateState::failed && next.failure_stage == UpdateFailureStage::install)))
                return false;
            if (snapshot.state != desktop_update_kit::SessionState::completed || snapshot.downloaded_path.empty() ||
                !snapshot.release || snapshot.release->sha256.empty() || snapshot.release->sha256 != release_->sha256 ||
                snapshot.release->tag != release_->tag) return false;
            generation = next.download_generation;
            next.state = UpdateState::launching;
            next.failure_stage = UpdateFailureStage::none;
            next.status = L"正在启动更新助理…";
            return true;
        })) return false;
    desktop_update_kit::LaunchResult result{};
    std::error_code file_error;
    const bool missing = !std::filesystem::is_regular_file(snapshot.downloaded_path, file_error) ||
        std::filesystem::file_size(snapshot.downloaded_path, file_error) != snapshot.release->size || file_error;
    if (!missing) {
        try {
            const auto stub = updater_stub();
            if (!stub.empty()) {
                result = desktop_update_kit::launch_update(stub, snapshot.downloaded_path,
                    std::filesystem::absolute(executable_), snapshot.release->sha256,
                    static_cast<int>(GetCurrentProcessId()));
            }
        } catch (...) {
            SMK_DIAGNOSTIC_EVENT("update.install.failed", L"stage=prepare");
        }
    }
    if (!result.started) {
        SMK_DIAGNOSTIC_EVENT("update.install.failed", L"stage=launch-stub");
        if (missing) session_.discard_completed();
        transition([&](UpdateViewState& next) {
            if (generation != next.download_generation || next.state != UpdateState::launching) return false;
            next.state = UpdateState::failed;
            next.failure_stage = missing ? UpdateFailureStage::download : UpdateFailureStage::install;
            next.status = missing ? L"下载文件已失效，请重新下载。" :
                result.error.empty() ? L"无法启动更新助理，请重试。" : L"无法启动更新助理：" + widen(result.error);
            return true;
        });
        return false;
    }
    {
        std::scoped_lock lock(mutex_);
        installation_started_ = true;
    }
    if (exit_callback_) exit_callback_();
    return true;
}

void NativeUpdateCoordinator::settings_closed() {
    if (session_.snapshot().background) return;
    (void)session_.pause_when_ui_closes();
}

void NativeUpdateCoordinator::apply_snapshot(std::uint64_t generation) {
    // 同一会话也可能由下载线程和界面线程同时通知。进入串行回调后读取最新状态，
    // 防止正在传输的旧快照覆盖刚刚暂停的会话。
    const auto snapshot = session_.snapshot();
    transition([&](UpdateViewState& next) {
        if (next.download_generation != generation || !snapshot.release || !release_ ||
            (next.state != UpdateState::downloading && next.state != UpdateState::paused)) return false;
        if (snapshot.release->sha256 != release_->sha256 || snapshot.release->tag != release_->tag) return false;
        next.background = snapshot.background;
        next.acceleration = snapshot.acceleration;
        if (snapshot.progress) {
            next.received = snapshot.progress->received;
            next.total = snapshot.progress->total;
            next.bytes_per_second = snapshot.progress->bytes_per_second;
            next.node = widen(snapshot.progress->node_id);
            next.connections = snapshot.progress->connections;
            next.parallel_fallback = snapshot.progress->parallel_fallback;
        }
        using desktop_update_kit::SessionState;
        switch (snapshot.state) {
        case SessionState::idle: return false;
        case SessionState::downloading:
            next.state = UpdateState::downloading;
            next.status = std::format(L"正在下载：{} / {}，{}/s，节点 {}，{} 路{}",
                format_bytes(static_cast<double>(next.received)), format_bytes(static_cast<double>(next.total)),
                format_bytes(next.bytes_per_second), next.node, next.connections,
                next.parallel_fallback ? L"（分块失败，已回退单路）" : L"");
            break;
        case SessionState::paused: next.state = UpdateState::paused; next.status = L"下载已暂停。"; break;
        case SessionState::completed: next.state = UpdateState::completed; next.status = L"下载和校验完成，点击“立即安装”。"; break;
        case SessionState::failed:
            next.state = UpdateState::failed;
            next.failure_stage = UpdateFailureStage::download;
            next.status = L"下载失败：" + widen(snapshot.error);
            break;
        case SessionState::cancelled: next.state = UpdateState::cancelled; next.status = L"下载已取消。"; break;
        }
        if (snapshot.state != SessionState::downloading || !snapshot.progress || snapshot.progress->received == snapshot.progress->total) {
            SMK_DIAGNOSTIC_EVENT("update.session.state", std::format(L"state={} connections={} fallback={}",
                static_cast<int>(snapshot.state), next.connections, next.parallel_fallback ? 1 : 0));
        }
        return true;
    });
}

std::vector<std::byte> NativeUpdateCoordinator::updater_stub() const {
    return load_updater_stub(instance_);
}

std::wstring NativeUpdateCoordinator::widen(const std::string& text) {
    return widen_utf8(text);
}

bool NativeUpdateCoordinator::shutdown(DWORD timeout_ms) {
    const ULONGLONG deadline = timeout_ms == INFINITE ? std::numeric_limits<ULONGLONG>::max()
        : GetTickCount64() + timeout_ms;
    const auto remaining = [&]() -> std::chrono::milliseconds {
        if (timeout_ms == INFINITE) return std::chrono::milliseconds::max();
        const auto now = GetTickCount64();
        return std::chrono::milliseconds(now >= deadline ? 0 : deadline - now);
    };
    std::shared_ptr<ObserverSlot> observer;
    {
        std::scoped_lock lock(mutex_);
        if (!shutting_down_) {
            shutting_down_ = true;
            observer = std::exchange(observer_slot_, {});
        }
    }
    deactivate_observer(observer);
    if (check_thread_.joinable()) check_thread_.request_stop();
    client_.cancel_active_requests();
    (void)session_.cancel();
    session_.set_changed_callback({});
    bool check_stopped{};
    {
        std::unique_lock lock(mutex_);
        if (timeout_ms == INFINITE) {
            check_finished_signal_.wait(lock, [this] { return check_finished_; });
            check_stopped = true;
        } else {
            check_stopped = check_finished_signal_.wait_for(lock, remaining(), [this] { return check_finished_; });
        }
    }
    if (check_stopped && check_thread_.joinable()) check_thread_.join();
    const bool session_stopped = session_.wait_for_stop(remaining());
    bool installation_started{};
    {
        std::scoped_lock lock(mutex_);
        installation_started = installation_started_;
    }
    const auto snapshot = session_.snapshot();
    if (check_stopped && session_stopped && !installation_started &&
        snapshot.state == desktop_update_kit::SessionState::completed)
        session_.discard_completed();
    return check_stopped && session_stopped;
}

} // namespace smk::updater
