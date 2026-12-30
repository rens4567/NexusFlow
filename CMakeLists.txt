cmake_minimum_required(VERSION 3.24)
project(NexusFlow LANGUAGES CXX)
if(NOT MSVC)
    message(FATAL_ERROR "This Windows C++/WinRT project requires MSVC")
endif()
add_library(NexusFlowTaskbar SHARED
    taskbar_tap.cpp
    taskbar_tap.def)
set_target_properties(NexusFlowTaskbar PROPERTIES
    OUTPUT_NAME "NexusFlowTaskbar"
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_compile_features(NexusFlowTaskbar PRIVATE cxx_std_20)
target_compile_definitions(NexusFlowTaskbar PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(NexusFlowTaskbar PRIVATE /W3 /EHsc /utf-8)
target_link_libraries(NexusFlowTaskbar PRIVATE windowsapp ole32 oleaut32 user32)

add_executable(NexusFlow WIN32
    switcher.cpp
    app_support.cpp
    audio_manager.cpp
    audio_spectrum.cpp
    battery_hub.cpp
    dynamic_island.cpp
    liquid_glass.cpp
    taskbar_volume.cpp
    taskbar_widget.cpp
    weather_service.cpp
    festive_fx.cpp
    phone_bridge.cpp
    NexusUI.cpp
    settings_ui.cpp
    resource.rc)
add_dependencies(NexusFlow NexusFlowTaskbar)
set_target_properties(NexusFlow PROPERTIES OUTPUT_NAME "NexusFlowSettings")
target_compile_features(NexusFlow PRIVATE cxx_std_20)
target_compile_definitions(NexusFlow PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
    NEXUS_TAP_DLL_PATH="$<TARGET_FILE:NexusFlowTaskbar>")
target_compile_options(NexusFlow PRIVATE /W3 /EHsc /utf-8)
target_link_libraries(NexusFlow PRIVATE
    d2d1 d3d11 dxgi dcomp dwrite dwmapi windowsapp
    ole32 oleaut32 uuid runtimeobject windowscodecs
    shcore shell32 gdi32 advapi32 comctl32 comdlg32 winmm psapi uiautomationcore
    hid setupapi cfgmgr32 pdh winhttp iphlpapi ws2_32 mfplat mfreadwrite mfuuid)
add_custom_command(TARGET NexusFlow POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$ENV{LOCALAPPDATA}/NexusFlow"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/config.ini"
        "$<TARGET_FILE_DIR:NexusFlow>/config.ini"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:NexusFlow>"
        "$ENV{LOCALAPPDATA}/NexusFlow/NexusFlowSettings.exe"
    VERBATIM)

add_executable(NexusFlowSetup WIN32
    setup.cpp
    NexusUI.cpp
    setup_resource.rc)
add_dependencies(NexusFlowSetup NexusFlow)
set_target_properties(NexusFlowSetup PROPERTIES OUTPUT_NAME "NexusFlowSetup")
target_compile_features(NexusFlowSetup PRIVATE cxx_std_20)
target_compile_definitions(NexusFlowSetup PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
    NEXUS_PAYLOAD_PATH="$<TARGET_FILE:NexusFlow>")
target_compile_options(NexusFlowSetup PRIVATE /W3 /EHsc /utf-8)
target_link_libraries(NexusFlowSetup PRIVATE
    d2d1 dwrite dwmapi ole32 uuid shell32 gdi32 advapi32 user32)
add_custom_command(TARGET NexusFlowSetup POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:NexusFlowSetup>"
        "${CMAKE_CURRENT_SOURCE_DIR}/NexusFlowSetup.exe"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:NexusFlowSetup>"
        "$ENV{USERPROFILE}/Desktop/NexusFlowSetup.exe"
    VERBATIM)
