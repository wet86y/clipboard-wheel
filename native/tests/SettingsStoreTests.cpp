#include "platform/windows/SettingsStore.h"

#include <windows.h>
#include <winrt/base.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << message << '\n';
    }
}

std::filesystem::path temporary_root() {
    wchar_t buffer[MAX_PATH]{};
    GetTempPathW(static_cast<DWORD>(std::size(buffer)), buffer);
    return std::filesystem::path(buffer) /
        (L"super-middle-key-settings-tests-" + std::to_wstring(GetCurrentProcessId())
            + L"-" + std::to_wstring(GetTickCount64()));
}

void write_bytes(const std::filesystem::path& path, std::string_view value) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(value.data(), static_cast<std::streamsize>(value.size()));
}

std::string read_bytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream result;
    result << stream.rdbuf();
    return result.str();
}

void legacy_upgrade_test(const std::filesystem::path& root) {
    const auto current = root / L"current";
    const auto legacy = root / L"legacy";
    const std::string json =
        "\xEF\xBB\xBF{\n"
        " // managed v1.1 settings\n"
        " \"settingsVersion\": 2,\n"
        " \"autoStartEnabled\": true,\n"
        " \"runAsAdministratorEnabled\": true,\n"
        " \"wheel\": {\"shape\": \"rectangle\", \"sectorCount\": 8, \"radius\": 340, \"sectorGapPixels\": 10,"
        " \"quickCopy\": false, \"extendedWheel\": {\"enabled\": true, \"slots\": ["
        " {\"slotIndex\": 4, \"enabled\": true, \"name\": \"Editor\", \"mode\": \"hotkey\","
        " \"hotkey\": \"Ctrl+Alt+E\",},],},},\n"
        " \"clipboard\": {\"captureImages\": true, \"maxHistoryItems\": \"bad\",},\n"
        " \"mouse\": {\"defaultCaptureMode\": \"always\", \"triggerButton\": \"middle\"},\n"
        " \"paste\": {\"defaultMode\": \"smart\", \"restoreDelayMs\": 150},\n"
        " \"processRules\": {\"default\": \"always\"},\n"
        " \"update\": {\"useAccelerationNodes\": false,},\n"
        "}\n";
    write_bytes(legacy / L"settings.json", json);

    smk::windows::SettingsStore store(current, legacy);
    const auto settings = store.load();
    expect(settings.settings_version == 4, "legacy settings upgrade to version 4");
    expect(settings.auto_start_enabled && settings.run_as_administrator_enabled,
        "legacy top-level booleans survive upgrade");
    expect(settings.wheel.shape == L"circle" && settings.wheel.sector_count == 8
        && settings.wheel.radius == 340.0 && settings.wheel.sector_gap_pixels == 10.0,
        "旧矩形八扇区迁为圆形八扇区，保留轮盘尺寸及兼容间距字段");
    expect(settings.wheel.quick_copy, "pre-v3 quick copy migration remains enabled");
    expect(settings.wheel.extended_wheel.enabled
        && settings.wheel.extended_wheel.slots[4].hotkey == L"Ctrl+Alt+E",
        "legacy extended wheel slots survive upgrade");
    expect(settings.clipboard.capture_images && settings.clipboard.max_history_items == 8
        && !settings.clipboard.clean_spreadsheet_plain_text,
        "bad individual fields fall back without discarding valid settings");
    expect(!settings.update.use_acceleration_nodes, "legacy update preference survives upgrade");
    expect(std::filesystem::exists(current / L"settings.json"), "upgraded settings are written to current directory");
    expect(!std::filesystem::exists(legacy / L"settings.json"), "valid legacy source is removed after conversion");
    const auto converted = read_bytes(current / L"settings.json");
    expect(converted.find("\"settingsVersion\"") != std::string::npos
        && converted.find("\"SettingsVersion\"") == std::string::npos,
        "converted settings use canonical lower camel case");
    expect(converted.find("\"shape\":\"circle\"") != std::string::npos,
        "旧配置迁移写入圆形形状字段");
    expect(converted.find("\"cleanSpreadsheetPlainText\":false") != std::string::npos,
        "version 4 migration writes the default-off spreadsheet text cleaner");
    expect(!settings.clipboard.clean_spreadsheet_line_breaks
        && converted.find("\"cleanSpreadsheetLineBreaks\":false") != std::string::npos,
        "旧配置缺少换行清洗字段时，升级后保持默认关闭");
    expect(converted.find("\"defaultCaptureMode\"") == std::string::npos
        && converted.find("\"paste\"") == std::string::npos
        && converted.find("\"processRules\"") == std::string::npos,
        "deprecated fixed-policy fields are accepted but not retained for downgrade");
}

void native_pascal_case_test(const std::filesystem::path& root) {
    const auto current = root / L"pascal";
    write_bytes(current / L"settings.json",
        R"({"SettingsVersion":3,"Wheel":{"Shape":"circle","Radius":88},"Clipboard":{"CaptureImages":true}})");
    smk::windows::SettingsStore store(current);
    const auto settings = store.load();
    expect(settings.wheel.radius == 88.0 && settings.clipboard.capture_images,
        "released native PascalCase settings remain readable");
    const auto converted = read_bytes(current / L"settings.json");
    expect(converted.find("\"settingsVersion\"") != std::string::npos,
        "released native settings are canonicalized after load");
}

void future_version_test(const std::filesystem::path& root) {
    const auto current = root / L"future";
    const std::string json = R"({"settingsVersion":5,"wheel":{"radius":321}})";
    write_bytes(current / L"settings.json", json);
    smk::windows::SettingsStore store(current);
    const auto settings = store.load();
    expect(settings.wheel.radius == 180.0, "future settings versions are not imported during downgrade");
    expect(read_bytes(current / L"settings.json") == json, "future settings files are not overwritten");
}

void four_sector_migration_test(const std::filesystem::path& root) {
    const auto current = root / L"four-sectors";
    const auto path = current / L"settings.json";
    smk::windows::SettingsStore store(current);
    for (const std::string shape : {"rectangle", "circle"}) {
        const std::string json = "{\"settingsVersion\":4,\"wheel\":{\"shape\":\"" + shape
            + "\",\"sectorCount\":4,\"radius\":260,\"quickCopy\":false},\"clipboard\":{\"captureImages\":true}}";
        write_bytes(path, json);
        const auto settings = store.load();
        expect(settings.wheel.shape == L"circle" && settings.wheel.sector_count == 6
            && settings.wheel.radius == 260.0 && !settings.wheel.quick_copy && settings.clipboard.capture_images,
            "当前版本中的矩形或圆形四扇区加载为圆形六扇区，并保留其余配置");
        expect(read_bytes(path) == json, "已使用当前配置版本的文件在显式保存时才改写");
        std::wstring error;
        expect(store.save(settings, error), "保存迁移后的六扇区配置");
        const auto saved = read_bytes(path);
        expect(saved.find("\"shape\":\"circle\"") != std::string::npos
            && saved.find("\"sectorCount\":6") != std::string::npos,
            "保存后持久化为圆形六扇区");
    }
}

void text_cleaning_roundtrip_test(const std::filesystem::path& root) {
    smk::windows::SettingsStore store(root / L"text-cleaning");
    smk::core::AppSettings settings;
    settings.clipboard.clean_spreadsheet_plain_text = true;
    settings.clipboard.clean_spreadsheet_line_breaks = true;
    std::wstring error;
    expect(store.save(settings, error), "保存父子清洗开关成功");
    const auto loaded = store.load();
    expect(loaded.clipboard.clean_spreadsheet_plain_text && loaded.clipboard.clean_spreadsheet_line_breaks,
        "父子清洗开关保存后可同时读回");
    settings.clipboard.clean_spreadsheet_plain_text = false;
    expect(store.save(settings, error) && !store.load().clipboard.clean_spreadsheet_line_breaks,
        "保存父关子开的不一致配置时会关闭子选项");
    write_bytes(root / L"text-cleaning" / L"settings.json",
        R"({"settingsVersion":4,"clipboard":{"cleanSpreadsheetPlainText":false,"cleanSpreadsheetLineBreaks":true}})");
    expect(!store.load().clipboard.clean_spreadsheet_line_breaks, "加载外部编辑的父关子开配置时也会关闭子选项");
}

void failed_write_test(const std::filesystem::path& root) {
    const auto blocker = root / L"blocker";
    write_bytes(blocker, "not-a-directory");
    smk::windows::SettingsStore store(blocker / L"child");
    smk::core::AppSettings settings;
    std::wstring error;
    expect(!store.save(settings, error) && !error.empty(), "failed atomic writes return an error");
}

void cancelled_commit_test(const std::filesystem::path& root) {
    smk::windows::SettingsStore store(root / L"cancelled-commit");
    smk::core::AppSettings settings;
    std::wstring error;
    expect(store.save(settings, error), "提交取消测试的初始配置保存成功");
    const auto original = read_bytes(store.path());
    settings.wheel.quick_copy = !settings.wheel.quick_copy;
    bool checked = false;
    expect(!store.save(settings, error, [&] { checked = true; return false; }) && checked,
        "原子替换前核对会话，取消时不提交临时配置");
    expect(read_bytes(store.path()) == original, "取消提交逐字保留原有配置文件");
    expect(std::distance(std::filesystem::directory_iterator(store.path().parent_path()),
        std::filesystem::directory_iterator{}) == 1, "取消提交清除临时文件");
    expect(store.save(settings, error, [] { return true; }) && !store.load().wheel.quick_copy,
        "会话仍有效时可提交并读回快捷开关");
}

} // namespace

int main() {
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    const auto root = temporary_root();
    std::filesystem::create_directories(root);
    legacy_upgrade_test(root);
    native_pascal_case_test(root);
    future_version_test(root);
    four_sector_migration_test(root);
    text_cleaning_roundtrip_test(root);
    failed_write_test(root);
    cancelled_commit_test(root);
    std::error_code ignored;
    if (!failures) std::filesystem::remove_all(root, ignored);
    else std::wcerr << L"Settings test files retained at: " << root << L'\n';
    winrt::uninit_apartment();
    if (failures) return 1;
    std::cout << "Settings store tests passed.\n";
    return 0;
}
