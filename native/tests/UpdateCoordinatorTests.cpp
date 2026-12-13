#include "updater/NativeUpdateCoordinator.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>

namespace {
using namespace smk::updater;
using namespace std::chrono_literals;

int failures{}; // 独立测试中的失败数。
void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}

void notification_tests() {
    UpdateMailbox mailbox;
    int wakes = 0;
    UpdateViewState next{UpdateState::downloading};
    next.release_notes = L"测试版本日志";
    next.download_generation = 5;
    auto send = [&](UpdateState state) {
        next.state = state;
        ++next.revision;
        mailbox.push(next, [&] { ++wakes; return true; });
    };
    for (int i = 0; i < 1000; ++i) {
        next.received = i;
        send(UpdateState::downloading);
    }
    const auto stale = next;
    send(UpdateState::paused);
    send(UpdateState::downloading);
    send(UpdateState::cancelled);
    ++next.download_generation;
    send(UpdateState::downloading);
    send(UpdateState::failed);
    ++next.download_generation;
    send(UpdateState::downloading);
    send(UpdateState::completed);
    send(UpdateState::launching);
    mailbox.push(stale, [&] { ++wakes; return true; });
    const auto states = mailbox.take();
    expect(wakes == 1 && states.size() == 9 && states[0].received == 999 &&
        states[1].state == UpdateState::paused && states[3].state == UpdateState::cancelled &&
        states[5].state == UpdateState::failed && states[7].state == UpdateState::completed &&
        states[8].state == UpdateState::launching, "高频进度合并成一次唤醒并保留关键状态的先后顺序");
    expect(!states.empty() && states.front().release_notes.c_str() == next.release_notes.c_str(),
        "更新日志不可变共享");
    mailbox.push(stale, [&] { ++wakes; return true; });
    expect(wakes == 1 && mailbox.take().empty(), "消费后迟到的旧进度不得复活");
    ++next.revision;
    mailbox.push(next, [] { return false; });
    send(UpdateState::failed);
    expect(wakes == 2 && mailbox.take().size() == 2, "投递失败后允许再次唤醒");
    mailbox.close();
    send(UpdateState::idle);
    expect(wakes == 2 && mailbox.take().empty(), "关闭后拒绝迟到的下载通知");
}

// 内存传输替身只提供三个测试字节，验证宿主的检查、下载及重试，不访问网络。
struct Fixture final : desktop_update_kit::HttpTransport {
    std::atomic<bool> current{}, check_error{}, bad_hash{}, hold{}; // 已最新、检查失败、校验错误、暂缓。
    std::atomic<int> attempts{}; // 请求独立摘要的次数。
    void abort_active() noexcept override { hold = false; }

    desktop_update_kit::HttpResponse get(const desktop_update_kit::HttpRequest& request,
        const ChunkSink& sink, std::stop_token token) override {
        const std::string hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        std::string bytes;
        if (request.url.ends_with("/update.json")) {
            if (check_error) return {500};
            const std::string version = current ? "1.0.0" : "2.0.0";
            bytes = "{\"version\":\"" + version + "\",\"repository\":\"mock/repo\",\"tag\":\"v" +
                version + "\",\"asset\":\"app.exe\",\"sha256Asset\":\"app.exe.sha256\",\"sha256\":\"" +
                hash + "\",\"size\":3,\"releaseNotes\":\"test\",\"downloadNodes\":[{\"id\":\"github-direct\","
                "\"template\":\"{url}\",\"priority\":1000,\"enabled\":true}]}";
        } else if (request.url.ends_with(".sha256")) {
            ++attempts;
            while (hold && !token.stop_requested()) std::this_thread::sleep_for(1ms);
            bytes = bad_hash ? std::string(64, '0') : hash;
        } else {
            bytes = "abc";
        }
        sink(std::as_bytes(std::span(bytes)));
        return {200, "application/octet-stream", bytes.size(), {}};
    }
};

void coordinator_tests(const std::filesystem::path& temp) {
    auto source = std::make_shared<Fixture>();
    desktop_update_kit::ClientOptions options{L"smk-test", "mock/repo", "app.exe", "app.exe.sha256", {1,0,0}, temp};
    // 测试程序无内嵌更新助理，不会执行任何安装。
    NativeUpdateCoordinator controller(GetModuleHandleW(nullptr), temp / "app.exe", options, true, true, {}, source);
    auto wait = [&](UpdateState target) {
        auto end = std::chrono::steady_clock::now() + 4s;
        while (controller.state().state != target && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(1ms);
        expect(controller.state().state == target, "在时间预算内收到预期状态");
        return controller.state();
    };
    controller.check();
    const auto found = wait(UpdateState::available);
    source->current = true;
    controller.check();
    auto state = wait(UpdateState::idle);
    expect(state.check_generation > found.check_generation && state.version.empty() &&
        state.release_notes.empty(), "无新版时清空旧候选和日志");
    controller.start_download(false);
    expect(controller.state().state == UpdateState::idle && !source->attempts, "无新版本时拒绝启动下载");
    source->current = false;
    controller.check();
    wait(UpdateState::available);
    source->check_error = true;
    controller.check();
    state = wait(UpdateState::failed);
    expect(state.failure_stage == UpdateFailureStage::check && state.version.empty(),
        "检查异常不得提供旧版本重试下载");
    controller.start_download(false);
    expect(!source->attempts, "过期候选不会请求下载");
    source->check_error = false;
    controller.check();
    wait(UpdateState::available);
    source->bad_hash = true;
    controller.start_download(false);
    const auto failed = wait(UpdateState::failed);
    expect(failed.failure_stage == UpdateFailureStage::download && !failed.version.empty() &&
        !failed.acceleration, "下载失败保留有效版本，使用单次加速偏好");
    source->bad_hash = false;
    source->hold = true;
    controller.start_download(false);
    auto running = wait(UpdateState::downloading);
    controller.set_acceleration(true);
    expect(running.download_generation > failed.download_generation && !controller.state().acceleration,
        "重试使用新代次，持久化默认值不改变本次传输");
    controller.settings_closed();
    wait(UpdateState::paused);
    controller.download_or_resume();
    expect(!wait(UpdateState::downloading).acceleration, "继续下载沿用本次偏好");
    controller.continue_in_background();
    controller.settings_closed();
    expect(controller.state().state == UpdateState::downloading && controller.state().background,
        "明确后台下载后关闭设置不暂停任务");
    source->hold = false;
    wait(UpdateState::completed);
    const int downloads = source->attempts;
    expect(!controller.install() && controller.state().failure_stage == UpdateFailureStage::install &&
        !controller.install() && source->attempts == downloads, "安装助理不可用时重试安装不重复下载");
    source->current = true;
    controller.check();
    state = wait(UpdateState::idle);
    expect(!state.download_generation && !state.total && !state.background && state.acceleration &&
        !controller.install(), "新检查清理传输状态及旧安装候选，恢复默认加速偏好");
    expect(controller.shutdown(3000), "关闭时完整回收任务");
}
}

int main() {
    notification_tests();
    const auto temp = std::filesystem::temp_directory_path() /
        (L"smk-update-tests-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!std::filesystem::create_directory(temp)) return EXIT_FAILURE;
    // 仅隔离当前测试进程的节点缓存，正式配置和用户更新缓存均不使用。
    if (!SetEnvironmentVariableW(L"LOCALAPPDATA", temp.c_str())) return EXIT_FAILURE;
    coordinator_tests(temp);
    std::error_code error;
    std::filesystem::remove_all(temp, error);
    expect(!error, "清理本用例的独立临时目录");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
