cmake_minimum_required(VERSION 3.25)
project(PeekDeck VERSION 0.1.0 LANGUAGES CXX)

option(PEEK_BUILD_TESTS "Build unit tests for peek_core" ON)
option(PEEK_ENABLE_ASAN "Enable MSVC AddressSanitizer" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)

# ==============================================================================
# Layer 1: peek_core (PURE C++23 - ZERO Win32 / DirectX headers)
# ==============================================================================
add_library(peek_core STATIC
    src/core/log.cpp
    src/core/deck_model.cpp
    src/core/layout_store.cpp
    src/core/composite_group.cpp
    src/core/swipe_pager.cpp
    src/core/ribbon_layout.cpp
    src/core/space_manager.cpp
    src/core/shell_models.cpp
)
target_include_directories(peek_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
peek_apply_compiler_settings(peek_core)

# ==============================================================================
# Layer 2: peek_platform (Win32 / Shell / COM / 25H2 Desktop Host)
# ==============================================================================
add_library(peek_platform STATIC
    src/platform/encoding.cpp
    src/platform/desktop_host.cpp
    src/platform/shell_scanner.cpp
    src/platform/shell_context_menu.cpp
    src/platform/tray_icon.cpp
    src/platform/drop_target.cpp
    src/platform/desktop_watcher.cpp
    src/platform/dwm_thumbnail.cpp
    src/platform/panic_raw_input.cpp
    src/platform/win_event_guard.cpp
    src/platform/window_tracker.cpp
    src/platform/system_controls.cpp
)
target_include_directories(peek_platform PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(peek_platform
    PUBLIC peek_core
    PRIVATE
        user32
        advapi32
        gdi32
        imm32
        shell32
        ole32
        shlwapi
        dwmapi
        psapi
        dbghelp
        dxva2
        powrprof
        wlanapi
        wbemuuid
        oleaut32
        uiautomationcore
        version
        windowsapp
)
peek_apply_compiler_settings(peek_platform)

# ==============================================================================
# Layer 3: peek_render (D3D11 + DXGI + Direct2D + DirectWrite + DirectComposition)
# ==============================================================================
add_library(peek_render STATIC
    src/render/graphics_device.cpp
    src/render/dcomp_window.cpp
    src/render/frosted_surface.cpp
)
target_include_directories(peek_render PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(peek_render
    PUBLIC peek_core peek_platform
    PRIVATE
        d3d11
        dxgi
        dxguid
        d2d1
        dwrite
        dcomp
        dwmapi
        user32
        advapi32
        gdi32
        windowscodecs
        coremessaging
        windowsapp
)
peek_apply_compiler_settings(peek_render)

# ==============================================================================
# Layer 4: peek_ui (Desktop Grid Canvas + Singleton Popup Card + Performance HUD)
# ==============================================================================
add_library(peek_ui STATIC
    src/ui/desktop_canvas.cpp
    src/ui/popup_card.cpp
    src/ui/context_menu.cpp
    src/ui/window_ribbon.cpp
    src/ui/bottom_dock.cpp
)
target_include_directories(peek_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(peek_ui
    PUBLIC peek_core peek_platform peek_render
    PRIVATE
        d2d1
        dwrite
        dcomp
        dwmapi
        imm32
        user32
)
peek_apply_compiler_settings(peek_ui)

# ==============================================================================
# Layer 5: peek_app (Thin Entry Point / Crash Guardian / Event Loop / Benchmark)
# ==============================================================================
add_executable(PeekDeck WIN32
    src/app/main.cpp
    assets/PeekDeck.manifest
)
target_link_libraries(PeekDeck PRIVATE
    peek_ui
    peek_render
    peek_platform
    peek_core
    dwmapi
    psapi
    dbghelp
    ole32
    user32
    shell32
)
peek_apply_compiler_settings(PeekDeck)

if(MSVC)
    target_link_options(PeekDeck PRIVATE /MANIFEST:NO)
    add_custom_command(TARGET PeekDeck POST_BUILD
        COMMAND mt.exe -nologo -manifest "${CMAKE_CURRENT_SOURCE_DIR}/assets/PeekDeck.manifest" "-outputresource:$<TARGET_FILE:PeekDeck>;#1"
        COMMENT "Embedding PerMonitorV2 manifest into PeekDeck.exe"
    )
    set_property(SOURCE assets/PeekDeck.manifest PROPERTY HEADER_FILE_ONLY TRUE)
endif()

add_executable(PeekDeckGuard WIN32
    src/app/guard_main.cpp
    assets/PeekDeck.manifest
)
target_link_libraries(PeekDeckGuard PRIVATE
    peek_platform
    peek_core
    advapi32
    ole32
    user32
    shell32
)
peek_apply_compiler_settings(PeekDeckGuard)

if(MSVC)
    target_link_options(PeekDeckGuard PRIVATE /MANIFEST:NO)
    add_custom_command(TARGET PeekDeckGuard POST_BUILD
        COMMAND mt.exe -nologo -manifest "${CMAKE_CURRENT_SOURCE_DIR}/assets/PeekDeck.manifest" "-outputresource:$<TARGET_FILE:PeekDeckGuard>;#1"
        COMMENT "Embedding PerMonitorV2 manifest into PeekDeckGuard.exe"
    )
endif()

# ==============================================================================
# Unit Tests (peek_core offline tests)
# ==============================================================================
if(PEEK_BUILD_TESTS)
    enable_testing()
    add_executable(peek_core_tests tests/core_tests.cpp)
    target_link_libraries(peek_core_tests PRIVATE peek_core)
    peek_apply_compiler_settings(peek_core_tests)
    add_test(NAME peek_core_tests COMMAND peek_core_tests)
endif()
