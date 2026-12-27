cmake_minimum_required(VERSION 3.20)
project(worms_world_party_recomp C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(WWP_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH "Generated lifted C directory")
set(WWP_ASSETS "" CACHE PATH "Path to unpacked Worms World Party Remastered game directory (w2.exe + data/)")

file(GLOB WWP_LIFTED_SOURCES CONFIGURE_DEPENDS "${WWP_GENERATED_DIR}/exe/*.c")
if(NOT WWP_LIFTED_SOURCES)
    message(FATAL_ERROR "No lifted w2.exe sources found in ${WWP_GENERATED_DIR}/exe. Run tools/wwp_lift.py first.")
endif()

file(GLOB LG_LIFTED_SOURCES CONFIGURE_DEPENDS "${WWP_GENERATED_DIR}/landgen/*.c")
if(NOT LG_LIFTED_SOURCES)
    message(FATAL_ERROR "No lifted Landgen.exe sources found in ${WWP_GENERATED_DIR}/landgen. Run tools/wwp_lift.py first.")
endif()

add_library(wwp_lifted STATIC ${WWP_LIFTED_SOURCES})
target_include_directories(wwp_lifted PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
    "${WWP_GENERATED_DIR}"
    "${WWP_GENERATED_DIR}/exe"
)
target_compile_options(wwp_lifted PRIVATE -O1 -Wno-unused-variable -Wno-unused-label -Wno-parentheses-equality)

add_library(lg_lifted STATIC ${LG_LIFTED_SOURCES})
target_include_directories(lg_lifted PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
    "${WWP_GENERATED_DIR}"
    "${WWP_GENERATED_DIR}/landgen"
)
target_compile_options(lg_lifted PRIVATE -O1 -Wno-unused-variable -Wno-unused-label -Wno-parentheses-equality)

set(WWP_RUNTIME_SOURCES
    runtime/dispatch.c
    runtime/win32_core.c
    runtime/wwp_vfs.c
    runtime/wwp_landgen.c
    runtime/win32_ui.c
    runtime/win32_gdi.c
    runtime/wwp_gdiplus.c
    runtime/wwp_d3d9.c
    runtime/wwp_audio.c
    runtime/wwp_leadtools.c
    runtime/wwp_net.c
    runtime/wwp_galaxy.c
    runtime/wwp_xinput.c
    runtime/wwp_hooks.c
)

if(ANDROID_ABI)
    add_library(wormsworldparty SHARED
        ${WWP_RUNTIME_SOURCES}
        android/app/src/main/cpp/android_main.c
    )
    target_compile_definitions(wormsworldparty PRIVATE WWP_ENABLE_MINIAUDIO=1 WWP_ANDROID_APP=1)
    target_compile_options(wormsworldparty PRIVATE -O3)
    target_include_directories(wormsworldparty PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${WWP_GENERATED_DIR}"
        "${WWP_GENERATED_DIR}/exe"
    )
    target_link_libraries(wormsworldparty PRIVATE wwp_lifted lg_lifted android log EGL GLESv2 m dl)
else()
    add_executable(wwp_host
        ${WWP_RUNTIME_SOURCES}
        tests/host.c
    )
    target_compile_options(wwp_host PRIVATE -O3)
    target_include_directories(wwp_host PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${WWP_GENERATED_DIR}"
        "${WWP_GENERATED_DIR}/exe"
    )
    target_link_libraries(wwp_host PRIVATE wwp_lifted lg_lifted m pthread)

    enable_testing()
    add_test(NAME wwp_net_loopback COMMAND wwp_host --net-loopback WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
    if(WWP_ASSETS)
        add_test(NAME wwp_landgen COMMAND wwp_host --test-landgen "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_boot COMMAND wwp_host --boot "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_playtest COMMAND wwp_host --playtest "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_save_persistence COMMAND wwp_host --verify-saves "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_quit COMMAND wwp_host --quit "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_modes_smoke COMMAND wwp_host --modes-smoke "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_modes_e2e COMMAND wwp_host --modes-e2e "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_dialogs_e2e COMMAND wwp_host --dialog-audit "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
        add_test(NAME wwp_lan_e2e COMMAND wwp_host --lan-e2e "${WWP_ASSETS}" WORKING_DIRECTORY "${WWP_GENERATED_DIR}")
    endif()
endif()
