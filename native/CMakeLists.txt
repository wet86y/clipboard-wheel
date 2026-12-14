cmake_minimum_required(VERSION 3.25)

set(SMK_VERSION "2.2.3")
project(SuperMiddleKeyNative VERSION ${SMK_VERSION} LANGUAGES CXX RC)

if(NOT WIN32)
    message(FATAL_ERROR "Super Middle Key native is a Windows-only application.")
endif()

if(NOT MSVC)
    message(FATAL_ERROR "The migration build currently requires MSVC.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_PDB_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../shared/DesktopUpdateKit/native"
    "${CMAKE_BINARY_DIR}/desktop-update-kit")

set(SMK_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${SMK_GENERATED_DIR}")
set(SMK_MANIFEST_PATH "${SMK_GENERATED_DIR}/app.manifest")
# Keep paths embedded in .rc files ASCII-only. CMake's Visual Studio generator
# can otherwise transcode absolute paths below a non-ASCII repository root.
# rc.exe resolves these paths from CMAKE_CURRENT_BINARY_DIR.
set(SMK_MANIFEST_RESOURCE_PATH "generated/app.manifest")
set(SMK_ICON_RESOURCE_PATH "generated/app.ico")
configure_file(app/app.manifest.in "${SMK_MANIFEST_PATH}" @ONLY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/ui/resources/app.ico"
    "${SMK_GENERATED_DIR}/app.ico" COPYONLY)
configure_file(app/resources.rc.in "${SMK_GENERATED_DIR}/resources.rc" @ONLY)
configure_file(app/Version.h.in "${SMK_GENERATED_DIR}/Version.h" @ONLY)
file(GENERATE OUTPUT "${SMK_GENERATED_DIR}/$<CONFIG>/updater_stub.rc"
    CONTENT "201 RCDATA \"bin/$<CONFIG>/DesktopUpdateKitUpdaterStub.exe\"\n")

add_library(super_middle_key_core STATIC
    core/Animation.cpp
    core/ClipboardHistory.cpp
    core/ExtendedWheel.cpp
    core/PastePolicy.cpp
    core/QuickSettingsWheel.cpp
    core/Settings.cpp
    core/WheelInteraction.cpp
    core/WheelLayout.cpp
    core/WheelVisualGeometry.cpp
)
target_include_directories(super_middle_key_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(super_middle_key_core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(super_middle_key_core PRIVATE /W4 /permissive- /utf-8 /EHsc)

# This interface contributes implementation sources only to RelWithDebInfo executables.
# Release callers resolve to inline no-ops and never compile or link the diagnostic sources.
add_library(super_middle_key_diagnostics INTERFACE)
target_sources(super_middle_key_diagnostics INTERFACE
    $<$<CONFIG:RelWithDebInfo>:${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/CrashHandler.cpp>
    $<$<CONFIG:RelWithDebInfo>:${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/DiagnosticLog.cpp>
    $<$<CONFIG:RelWithDebInfo>:${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/StartupTrace.cpp>
)
target_include_directories(super_middle_key_diagnostics INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}" "${SMK_GENERATED_DIR}")
target_compile_definitions(super_middle_key_diagnostics INTERFACE
    $<$<CONFIG:RelWithDebInfo>:SMK_DIAGNOSTICS=1>)
target_link_libraries(super_middle_key_diagnostics INTERFACE
    $<$<CONFIG:RelWithDebInfo>:dbghelp> $<$<CONFIG:RelWithDebInfo>:user32>)

add_library(super_middle_key_windows STATIC
    platform/windows/AutoStart.cpp
    platform/windows/ClipboardService.cpp
    platform/windows/ElevationService.cpp
    platform/windows/ExtendedActionExecutor.cpp
    platform/windows/HotkeyCaptureHook.cpp
    platform/windows/HotkeyCodec.cpp
    platform/windows/KeyboardInput.cpp
    platform/windows/ImageClipboardPayload.cpp
    platform/windows/NativeClipboardPayload.cpp
    platform/windows/ManagedShortcutStore.cpp
    platform/windows/MouseHook.cpp
    platform/windows/SettingsStore.cpp
    platform/windows/ShortcutIconResolver.cpp
    platform/windows/ShortcutDropTarget.cpp
    platform/windows/ShortcutDropHelper.cpp
    platform/windows/SingleInstance.cpp
    platform/windows/TrayIcon.cpp
    platform/windows/WindowsClipboardHistory.cpp
)
target_include_directories(super_middle_key_windows PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${SMK_GENERATED_DIR}")
target_compile_definitions(super_middle_key_windows PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_definitions(super_middle_key_windows PRIVATE $<$<CONFIG:RelWithDebInfo>:SMK_DIAGNOSTICS=1>)
target_compile_options(super_middle_key_windows PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(super_middle_key_windows
    PUBLIC super_middle_key_core
    PRIVATE advapi32 bcrypt d2d1 dwrite dwmapi gdi32 gdiplus ole32 oleaut32 runtimeobject shell32 shlwapi
        uiautomationcore user32 userenv windowscodecs wtsapi32
)

add_library(super_middle_key_ui STATIC
    ui/SettingsVisualLayout.cpp
    ui/SettingsWindow.cpp
    ui/SettingsAccessibility.cpp
    ui/WheelWindow.cpp
)
target_include_directories(super_middle_key_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(super_middle_key_ui PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_definitions(super_middle_key_ui PRIVATE $<$<CONFIG:RelWithDebInfo>:SMK_DIAGNOSTICS=1>)
target_compile_options(super_middle_key_ui PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(super_middle_key_ui PUBLIC super_middle_key_core PRIVATE super_middle_key_windows comctl32 d2d1 dwrite dwmapi shell32 user32 uxtheme windowscodecs winmm)

add_library(super_middle_key_updater STATIC
    updater/NativeUpdateCoordinator.cpp
)
target_include_directories(super_middle_key_updater PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${SMK_GENERATED_DIR}")
target_compile_definitions(super_middle_key_updater PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_definitions(super_middle_key_updater PRIVATE $<$<CONFIG:RelWithDebInfo>:SMK_DIAGNOSTICS=1>)
target_compile_options(super_middle_key_updater PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(super_middle_key_updater PUBLIC desktop_update_kit_native)

add_executable(super_middle_key_native WIN32
    app/AppHost.cpp
    app/main.cpp
    "${SMK_GENERATED_DIR}/resources.rc"
    "${SMK_GENERATED_DIR}/$<CONFIG>/updater_stub.rc"
)
add_dependencies(super_middle_key_native DesktopUpdateKitUpdaterStub)
set_target_properties(super_middle_key_native PROPERTIES OUTPUT_NAME "超级中键")
set_target_properties(super_middle_key_native PROPERTIES PDB_NAME "超级中键")
target_compile_definitions(super_middle_key_native PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_definitions(super_middle_key_native PRIVATE $<$<CONFIG:RelWithDebInfo>:SMK_DIAGNOSTICS=1>)
target_link_options(super_middle_key_native PRIVATE $<$<CONFIG:RelWithDebInfo>:/DEBUG:FULL>)
target_compile_options(super_middle_key_native PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_options(super_middle_key_native PRIVATE /MANIFEST:NO)
target_include_directories(super_middle_key_native PRIVATE "${SMK_GENERATED_DIR}")
target_link_libraries(super_middle_key_native
    PRIVATE super_middle_key_diagnostics super_middle_key_core super_middle_key_windows super_middle_key_ui super_middle_key_updater ole32 shell32 user32
)

include(CTest)
if(BUILD_TESTING)
    add_executable(super_middle_key_native_tests
        tests/CoreTests.cpp
    )
    target_compile_definitions(super_middle_key_native_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_tests PRIVATE super_middle_key_diagnostics super_middle_key_core super_middle_key_updater)
    add_test(NAME native_core COMMAND super_middle_key_native_tests)

    add_executable(super_middle_key_update_coordinator_tests tests/UpdateCoordinatorTests.cpp)
    target_compile_options(super_middle_key_update_coordinator_tests PRIVATE /utf-8 /W4 /permissive- /EHsc)
    target_link_libraries(super_middle_key_update_coordinator_tests PRIVATE super_middle_key_diagnostics super_middle_key_core super_middle_key_updater)
    add_test(NAME native_update_coordinator COMMAND super_middle_key_update_coordinator_tests)

    add_executable(super_middle_key_native_windows_tests
        tests/WindowsClipboardTests.cpp
    )
    target_compile_definitions(super_middle_key_native_windows_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_windows_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_windows_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows ole32 user32)
    add_test(NAME native_windows_clipboard COMMAND super_middle_key_native_windows_tests)

    add_executable(super_middle_key_native_launch_tests tests/ExtendedActionLaunchTests.cpp)
    target_compile_definitions(super_middle_key_native_launch_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_launch_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_launch_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows ole32 user32)
    add_test(NAME native_extended_action_launch COMMAND super_middle_key_native_launch_tests)

    add_executable(super_middle_key_native_clipboard_payload_tests tests/NativeClipboardPayloadTests.cpp)
    target_compile_definitions(super_middle_key_native_clipboard_payload_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_clipboard_payload_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_clipboard_payload_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows ole32 user32)
    add_test(NAME native_clipboard_payload COMMAND super_middle_key_native_clipboard_payload_tests)

    add_executable(super_middle_key_native_image_recovery_tests tests/ImagePayloadRecoveryTests.cpp)
    target_compile_definitions(super_middle_key_native_image_recovery_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_image_recovery_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_image_recovery_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows ole32 user32)
    add_test(NAME native_image_payload_recovery COMMAND super_middle_key_native_image_recovery_tests)

    add_executable(super_middle_key_native_capture_recovery_tests tests/ClipboardCaptureRecoveryTests.cpp)
    target_compile_definitions(super_middle_key_native_capture_recovery_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_capture_recovery_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_capture_recovery_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows ole32 user32)
    add_test(NAME native_clipboard_capture_recovery COMMAND super_middle_key_native_capture_recovery_tests)

    add_executable(super_middle_key_native_input_tests tests/InputSafetyTests.cpp)
    target_compile_definitions(super_middle_key_native_input_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_input_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_input_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows user32)
    add_test(NAME native_input_safety COMMAND super_middle_key_native_input_tests)

    add_executable(super_middle_key_native_wheel_tests
        tests/WheelWindowTests.cpp
    )
    target_compile_definitions(super_middle_key_native_wheel_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_definitions(super_middle_key_native_wheel_tests PRIVATE $<$<CONFIG:RelWithDebInfo>:SMK_DIAGNOSTICS=1>)
    target_compile_options(super_middle_key_native_wheel_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_wheel_tests PRIVATE super_middle_key_diagnostics super_middle_key_ui ole32 user32)
    add_test(NAME native_wheel_window COMMAND super_middle_key_native_wheel_tests)

    add_executable(super_middle_key_native_diagnostic_tests
        tests/DiagnosticLogTests.cpp
    )
    target_compile_definitions(super_middle_key_native_diagnostic_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_definitions(super_middle_key_native_diagnostic_tests PRIVATE $<$<CONFIG:RelWithDebInfo>:SMK_DIAGNOSTICS=1>)
    target_compile_options(super_middle_key_native_diagnostic_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_diagnostic_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows)
    add_test(NAME native_diagnostic_log COMMAND super_middle_key_native_diagnostic_tests)

    add_executable(super_middle_key_native_settings_tests
        tests/SettingsWindowTests.cpp
    )
    target_compile_definitions(super_middle_key_native_settings_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_settings_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_settings_tests PRIVATE super_middle_key_diagnostics super_middle_key_ui ole32 user32)
    add_test(NAME native_settings_window COMMAND super_middle_key_native_settings_tests)
    foreach(suite IN ITEMS Canvas Interaction)
        set(target "super_middle_key_settings_${suite}_tests")
        add_executable(${target} tests/Settings${suite}Tests.cpp)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /EHsc)
        target_link_libraries(${target} PRIVATE super_middle_key_diagnostics super_middle_key_ui ole32 user32 psapi)
        add_test(NAME native_settings_${suite} COMMAND ${target})
    endforeach()

    add_executable(super_middle_key_native_settings_store_tests
        tests/SettingsStoreTests.cpp
    )
    target_compile_definitions(super_middle_key_native_settings_store_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(super_middle_key_native_settings_store_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(super_middle_key_native_settings_store_tests PRIVATE super_middle_key_diagnostics super_middle_key_windows runtimeobject)
    add_test(NAME native_settings_store COMMAND super_middle_key_native_settings_store_tests)
endif()
