cmake_minimum_required(VERSION 3.20)

project(altpaper LANGUAGES C CXX)

include(CTest)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(XRANDR REQUIRED IMPORTED_TARGET xrandr)
pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(PROBE_PROTOCOL ${CMAKE_CURRENT_SOURCE_DIR}/src/probe/protocols/wlr-layer-shell-unstable-v1.xml)
set(PROBE_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(PROBE_PROTOCOL_HEADER ${PROBE_GENERATED_DIR}/wlr-layer-shell-unstable-v1-client-protocol.h)
set(PROBE_PROTOCOL_CODE ${PROBE_GENERATED_DIR}/wlr-layer-shell-unstable-v1-protocol.c)
set(OUTPUT_ORDER_PROTOCOL ${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/protocols/kde-output-order-v1.xml)
set(OUTPUT_ORDER_HEADER ${PROBE_GENERATED_DIR}/kde-output-order-v1-client-protocol.h)
set(OUTPUT_ORDER_CODE ${PROBE_GENERATED_DIR}/kde-output-order-v1-protocol.c)

add_custom_command(
    OUTPUT ${PROBE_PROTOCOL_HEADER} ${PROBE_PROTOCOL_CODE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROBE_GENERATED_DIR}
    COMMAND ${WAYLAND_SCANNER} client-header ${PROBE_PROTOCOL} ${PROBE_PROTOCOL_HEADER}
    COMMAND ${WAYLAND_SCANNER} private-code ${PROBE_PROTOCOL} ${PROBE_PROTOCOL_CODE}
    DEPENDS ${PROBE_PROTOCOL}
    VERBATIM
)
add_custom_command(
    OUTPUT ${OUTPUT_ORDER_HEADER} ${OUTPUT_ORDER_CODE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROBE_GENERATED_DIR}
    COMMAND ${WAYLAND_SCANNER} client-header ${OUTPUT_ORDER_PROTOCOL} ${OUTPUT_ORDER_HEADER}
    COMMAND ${WAYLAND_SCANNER} private-code ${OUTPUT_ORDER_PROTOCOL} ${OUTPUT_ORDER_CODE}
    DEPENDS ${OUTPUT_ORDER_PROTOCOL}
    VERBATIM
)

add_executable(altpaper-layer-shell-probe
    src/probe/main.cpp
    src/probe/protocols/xdg-popup-stub.c
    ${PROBE_PROTOCOL_CODE}
    ${PROBE_PROTOCOL_HEADER}
)
set_source_files_properties(${PROBE_PROTOCOL_CODE} PROPERTIES GENERATED TRUE)
target_compile_features(altpaper-layer-shell-probe PRIVATE cxx_std_20)
target_include_directories(altpaper-layer-shell-probe PRIVATE ${PROBE_GENERATED_DIR})
target_link_libraries(altpaper-layer-shell-probe PRIVATE PkgConfig::WAYLAND_CLIENT)
target_compile_options(altpaper-layer-shell-probe PRIVATE -Wall -Wextra -Wpedantic)

find_package(Qt6 6.2 REQUIRED COMPONENTS Core Network Gui OpenGL Widgets WebEngineCore WebEngineWidgets WebChannel Quick QuickWidgets Qml QuickControls2 DBus)
find_package(KF6Auth 6.0 QUIET)
pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(PULSE REQUIRED IMPORTED_TARGET libpulse)
find_package(ZLIB REQUIRED)
pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
find_package(OpenGL REQUIRED)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# Offscreen Wallpaper Engine scene renderer child (vendored engine).  The
# child runs in its own process so scene parsing/shaders/GL never touch the
# daemon or plasmashell.
option(ALTPAPER_ENABLE_SCENE_ENGINE "Build the offscreen scene wallpaper engine child" ON)
if(ALTPAPER_ENABLE_SCENE_ENGINE)
  set(GLFW_BUILD_X11 ON CACHE BOOL "" FORCE)
  set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  # kissfft re-enables BUILD_SHARED_LIBS internally unless KISSFFT_STATIC is
  # set; keep the scene engine child fully self-contained.
  set(KISSFFT_STATIC ON CACHE BOOL "" FORCE)
  set(KISSFFT_TEST OFF CACHE BOOL "" FORCE)
  set(KISSFFT_TOOLS OFF CACHE BOOL "" FORCE)
  set(KISSFFT_PKGCONFIG OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/glfw EXCLUDE_FROM_ALL)
  add_subdirectory(third_party/linux-wallpaperengine EXCLUDE_FROM_ALL)
  add_executable(altpaper-scene-engine src/scene_engine/main.cpp)
  target_compile_features(altpaper-scene-engine PRIVATE cxx_std_20)
  # The engine registers its GLFW driver through __attribute__((constructor)),
  # which a static library would drop when no symbol is referenced.
  target_link_libraries(altpaper-scene-engine PRIVATE
      -Wl,--whole-archive wallpaperengine-core -Wl,--no-whole-archive
      PkgConfig::EGL PkgConfig::JPEG)
endif()

add_library(altpaper-bridge STATIC
    src/bridge/frame_protocol.h
    src/bridge/frame_bridge.h
    src/bridge/frame_bridge.cpp
)
target_compile_features(altpaper-bridge PUBLIC cxx_std_20)
target_link_libraries(altpaper-bridge PUBLIC Qt6::Core Qt6::Gui)
target_compile_options(altpaper-bridge PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(altpaper-bridge PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The scene engine's FFT, built into the daemon so it works without the engine.
set(ALTPAPER_KISSFFT_DIR third_party/linux-wallpaperengine/src/External/kissfft)
add_executable(altpaperd
    src/daemon/main.cpp
    src/daemon/plasma_login_manager.h
    src/daemon/plasma_login_manager.cpp
    src/daemon/plasma_login_wallpaper.h
    src/daemon/plasma_login_wallpaper.cpp
    src/daemon/plasma_wallpaper_activator.h
    src/daemon/plasma_wallpaper_activator.cpp
    src/common/gpu_vendor.h
    src/common/gpu_vendor.cpp
    src/common/wayland_monitor.cpp
    src/renderers/renderer.h
    src/renderers/shm_frame_transport.h
    src/renderers/shm_frame_transport.cpp
    src/renderers/static_image_renderer.h
    src/renderers/static_image_renderer.cpp
    src/renderers/scene_renderer.h
    src/renderers/scene_renderer.cpp
    src/renderers/isolated_renderer.h
    src/renderers/isolated_renderer.cpp
    src/renderers/video_renderer.h
    src/renderers/video_renderer.cpp
    src/renderers/web_renderer.h
    src/renderers/web_renderer.cpp
    src/renderers/audio_spectrum.h
    src/renderers/audio_spectrum.cpp
    src/renderers/network_cutoff.h
    src/renderers/network_cutoff.cpp
    ${ALTPAPER_KISSFFT_DIR}/kiss_fft.c
    ${ALTPAPER_KISSFFT_DIR}/kiss_fftr.c
    src/renderers/renderer_manager.h
    src/renderers/renderer_manager.cpp
    src/renderers/renderer_child.h
    src/renderers/renderer_child.cpp
    src/renderers/dmabuf_publisher.h
    src/renderers/dmabuf_publisher.cpp
)
target_compile_features(altpaperd PRIVATE cxx_std_20)
target_include_directories(altpaperd PRIVATE ${ALTPAPER_KISSFFT_DIR})
target_link_libraries(altpaperd PRIVATE
    Qt6::Core
    Qt6::Network
    Qt6::DBus
    Qt6::Gui
    Qt6::OpenGL
    Qt6::Widgets
    Qt6::WebEngineCore
    Qt6::WebEngineWidgets
    Qt6::QuickWidgets
    Qt6::Quick
    Qt6::WebChannel
    altpaper-bridge
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::XRANDR
    PkgConfig::X11
    PkgConfig::MPV
    PkgConfig::PULSE
    PkgConfig::EGL
    OpenGL::GL
)
if(KF6Auth_FOUND)
  target_link_libraries(altpaperd PRIVATE KF6::AuthCore)
  target_compile_definitions(altpaperd PRIVATE ALTPAPER_HAVE_KF6AUTH=1)
endif()
target_compile_options(altpaperd PRIVATE -Wall -Wextra -Wpedantic)

add_executable(altpaper-plasma-output-map
    src/daemon/plasma_output_map_helper.cpp
    src/daemon/plasma_wallpaper_activator.h
    src/daemon/plasma_wallpaper_activator.cpp
    ${OUTPUT_ORDER_CODE}
    ${OUTPUT_ORDER_HEADER})
set_source_files_properties(${OUTPUT_ORDER_CODE} PROPERTIES GENERATED TRUE)
target_compile_features(altpaper-plasma-output-map PRIVATE cxx_std_20)
target_include_directories(altpaper-plasma-output-map PRIVATE ${PROBE_GENERATED_DIR})
target_link_libraries(altpaper-plasma-output-map PRIVATE Qt6::Core Qt6::Gui Qt6::DBus PkgConfig::WAYLAND_CLIENT PkgConfig::XRANDR PkgConfig::X11)
target_compile_options(altpaper-plasma-output-map PRIVATE -Wall -Wextra -Wpedantic)
add_dependencies(altpaperd altpaper-plasma-output-map)

add_executable(altpaper-ui
    src/ui/main.cpp
    src/ui/rpc_client.h
    src/ui/rpc_client.cpp
    src/ui/catalog_model.h
    src/ui/catalog_model.cpp
    src/ui/altpaper-ui.qrc
)
target_compile_features(altpaper-ui PRIVATE cxx_std_20)
target_link_libraries(altpaper-ui PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Network
    Qt6::Widgets
    Qt6::WebEngineWidgets
    Qt6::WebChannel
    ZLIB::ZLIB
)
target_compile_options(altpaper-ui PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(altpaper-ui PRIVATE
    ALTPAPER_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# This QML extension registers image://altpaper on the Plasma wallpaper
# engine. Keep its build-tree layout identical to the installed local module
# so the dummy QQuickView test exercises the real dynamic plugin.
set(ALTPAPER_FRAME_QML_BUILD_DIR
    ${CMAKE_CURRENT_BINARY_DIR}/qml/org/altpaper/frame)
file(MAKE_DIRECTORY ${ALTPAPER_FRAME_QML_BUILD_DIR})
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/plasma/org.altpaper.frame/contents/ui/org/altpaper/frame/qmldir
    ${ALTPAPER_FRAME_QML_BUILD_DIR}/qmldir
    COPYONLY)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/plasma/org.altpaper.frame/contents/ui/org/altpaper/frame/FrameBridgeSupport.qml
    ${ALTPAPER_FRAME_QML_BUILD_DIR}/FrameBridgeSupport.qml
    COPYONLY)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/plasma/org.altpaper.frame/contents/ui/org/altpaper/frame/AltpaperView.qml
    ${ALTPAPER_FRAME_QML_BUILD_DIR}/AltpaperView.qml
    COPYONLY)
add_library(altpaperframeprovider MODULE
    src/plasma/frame_image_provider.h
    src/plasma/frame_image_provider.cpp
    src/plasma/altpaper_frame_plugin.cpp
    src/plasma/dmabuf_frame_item.h
    src/plasma/dmabuf_frame_item.cpp
    src/plasma/layout_watcher.h
)
target_compile_features(altpaperframeprovider PRIVATE cxx_std_20)
target_link_libraries(altpaperframeprovider PRIVATE altpaper-bridge Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml PkgConfig::EGL)
target_compile_options(altpaperframeprovider PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(altpaperframeprovider PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${ALTPAPER_FRAME_QML_BUILD_DIR}
    RUNTIME_OUTPUT_DIRECTORY ${ALTPAPER_FRAME_QML_BUILD_DIR}
)

install(TARGETS altpaperd altpaper-plasma-output-map altpaper-ui RUNTIME DESTINATION bin)
install(FILES packaging/applications/org.altpaper.ui.desktop DESTINATION share/applications)
install(FILES packaging/plasma/AltpaperStarlight.colors DESTINATION share/color-schemes)
if(ALTPAPER_ENABLE_SCENE_ENGINE)
  install(TARGETS altpaper-scene-engine RUNTIME DESTINATION bin)
endif()
install(PROGRAMS tools/sddm/altpaper-sddm-install
        DESTINATION libexec/altpaper)
install(PROGRAMS packaging/systemd/altpaperd-session-wrapper
        DESTINATION libexec/altpaper)
install(PROGRAMS tools/login/altpaper-login-setup DESTINATION bin)
install(FILES assets/altpaper/fallback.jpg DESTINATION share/altpaper)
install(FILES assets/altpaper.png DESTINATION share/icons/hicolor/256x256/apps)
install(FILES assets/altpaper.svg DESTINATION share/icons/hicolor/scalable/apps)
install(TARGETS altpaperframeprovider
    LIBRARY DESTINATION share/plasma/wallpapers/org.altpaper.frame/contents/ui/org/altpaper/frame
    RUNTIME DESTINATION share/plasma/wallpapers/org.altpaper.frame/contents/ui/org/altpaper/frame)
install(FILES
    packaging/plasma/org.altpaper.frame/metadata.desktop
    packaging/plasma/org.altpaper.frame/metadata.json
    DESTINATION share/plasma/wallpapers/org.altpaper.frame)
install(FILES
    packaging/plasma/org.altpaper.frame/contents/config/main.xml
    DESTINATION share/plasma/wallpapers/org.altpaper.frame/contents/config)
install(FILES
    packaging/plasma/org.altpaper.frame/contents/ui/main.qml
    DESTINATION share/plasma/wallpapers/org.altpaper.frame/contents/ui)
install(FILES
    packaging/plasma/org.altpaper.frame/contents/ui/org/altpaper/frame/qmldir
    packaging/plasma/org.altpaper.frame/contents/ui/org/altpaper/frame/FrameBridgeSupport.qml
    packaging/plasma/org.altpaper.frame/contents/ui/org/altpaper/frame/AltpaperView.qml
    DESTINATION share/plasma/wallpapers/org.altpaper.frame/contents/ui/org/altpaper/frame)
# KWin script: reports fullscreen/maximized windows to the daemon over D-Bus so
# occluded wallpapers can pause.  KWin exposes no window-state protocol to
# ordinary Wayland clients, so this has to run inside the compositor.  The user
# still has to enable it once (System Settings > Window Management > KWin
# Scripts, or kwriteconfig6 --file kwinrc --group Plugins --key
# altpaper-fullscreenEnabled true).
install(FILES packaging/kwin/altpaper-fullscreen/metadata.json
    DESTINATION share/kwin/scripts/altpaper-fullscreen)
install(FILES packaging/kwin/altpaper-fullscreen/contents/code/main.js
    DESTINATION share/kwin/scripts/altpaper-fullscreen/contents/code)
configure_file(packaging/systemd/altpaper.service.in altpaper.service @ONLY)
# User units are discovered under $XDG_DATA_HOME/systemd/user.  With
# --prefix ~/.local this expands to ~/.local/share/systemd/user, not lib/.
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/altpaper.service DESTINATION share/systemd/user)
if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME sddm_helper
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/sddm_helper_test.py)
  add_test(NAME login_setup
      COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/login_setup_test.sh
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/login/altpaper-login-setup)
  set_tests_properties(login_setup PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME plasma_output_map_env_contract
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/plasma_output_map_env_contract.py
              ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME session_wrapper
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/session_wrapper_test.py)
  add_executable(altpaper-plasma-login-manager-test
      tests/plasma_login_manager_test.cpp
      src/daemon/plasma_login_manager.h
      src/daemon/plasma_login_manager.cpp)
  target_compile_features(altpaper-plasma-login-manager-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-plasma-login-manager-test PRIVATE Qt6::Core)
  target_compile_options(altpaper-plasma-login-manager-test PRIVATE -Wall -Wextra -Wpedantic)
  # The repository's FUSE-backed workspace is mounted noexec for direct test
  # binaries.  Running through the native ELF loader preserves the same test
  # process and also works on ordinary executable filesystems.
  find_program(ALTPAPER_ELF_LOADER NAMES ld-linux-x86-64.so.2
      PATHS /lib64 /lib NO_DEFAULT_PATH)
  if(ALTPAPER_ELF_LOADER)
    add_test(NAME plasma_login_manager
        COMMAND ${ALTPAPER_ELF_LOADER} $<TARGET_FILE:altpaper-plasma-login-manager-test>)
  else()
    add_test(NAME plasma_login_manager
        COMMAND $<TARGET_FILE:altpaper-plasma-login-manager-test>)
  endif()
  add_executable(altpaper-static-image-test
      tests/static_image_renderer_test.cpp
      src/renderers/renderer.h
      src/renderers/static_image_renderer.h
      src/renderers/static_image_renderer.cpp)
  target_compile_features(altpaper-static-image-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-static-image-test PRIVATE Qt6::Core Qt6::Gui)
  target_compile_options(altpaper-static-image-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME static_image_renderer
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/static_image_renderer_test.py
              $<TARGET_FILE:altpaper-static-image-test>)
  add_executable(altpaper-scene-transport-bridge-test
      tests/scene_transport_bridge_test.cpp)
  # Keep the deterministic mid-copy hook out of the bridge linked by the
  # daemon and Plasma provider.  This test-only library has the identical
  # public ABI, with instrumentation compiled solely for this executable.
  add_library(altpaper-bridge-test STATIC
      src/bridge/frame_protocol.h
      src/bridge/frame_bridge.h
      src/bridge/frame_bridge.cpp)
  target_compile_features(altpaper-bridge-test PUBLIC cxx_std_20)
  target_link_libraries(altpaper-bridge-test PUBLIC Qt6::Core Qt6::Gui)
  target_compile_definitions(altpaper-bridge-test PRIVATE ALTPAPER_BRIDGE_TESTING=1)
  target_compile_options(altpaper-bridge-test PRIVATE -Wall -Wextra -Wpedantic)
  set_target_properties(altpaper-bridge-test PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_features(altpaper-scene-transport-bridge-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-scene-transport-bridge-test PRIVATE altpaper-bridge-test Qt6::Core Qt6::Gui)
  target_compile_definitions(altpaper-scene-transport-bridge-test PRIVATE ALTPAPER_BRIDGE_TESTING=1)
  target_compile_options(altpaper-scene-transport-bridge-test PRIVATE -Wall -Wextra -Wpedantic)
  if(ALTPAPER_ELF_LOADER)
    add_test(NAME scene_transport_bridge
        COMMAND ${ALTPAPER_ELF_LOADER} $<TARGET_FILE:altpaper-scene-transport-bridge-test>)
  else()
    add_test(NAME scene_transport_bridge
        COMMAND $<TARGET_FILE:altpaper-scene-transport-bridge-test>)
  endif()
  add_executable(altpaper-dmabuf-channel-test tests/dmabuf_channel_test.cpp)
  target_compile_features(altpaper-dmabuf-channel-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-dmabuf-channel-test PRIVATE altpaper-bridge Qt6::Core Qt6::Gui)
  target_compile_options(altpaper-dmabuf-channel-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME dmabuf_channel COMMAND altpaper-dmabuf-channel-test)
  add_executable(altpaper-dmabuf-hidden-views-test tests/dmabuf_hidden_views_test.cpp)
  target_compile_features(altpaper-dmabuf-hidden-views-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-dmabuf-hidden-views-test PRIVATE altpaper-bridge Qt6::Core Qt6::Gui)
  target_compile_options(altpaper-dmabuf-hidden-views-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME dmabuf_hidden_views COMMAND altpaper-dmabuf-hidden-views-test)
  add_executable(altpaper-layout-test tests/layout_test.cpp)
  target_compile_features(altpaper-layout-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-layout-test PRIVATE Qt6::Core)
  target_compile_options(altpaper-layout-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME layout COMMAND altpaper-layout-test)
  add_executable(altpaper-scene-project-test tests/scene_project_test.cpp)
  target_compile_features(altpaper-scene-project-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-scene-project-test PRIVATE Qt6::Core)
  target_compile_options(altpaper-scene-project-test PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
  add_test(NAME scene_project COMMAND altpaper-scene-project-test)
  # The engine on made-up projects: needs a display and a session bus.
  find_program(ALTPAPER_DBUS_RUN_SESSION dbus-run-session)
  if(ALTPAPER_DBUS_RUN_SESSION AND TARGET altpaper-scene-engine)
    add_test(NAME scene_failures COMMAND ${ALTPAPER_DBUS_RUN_SESSION} --
        ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_failures_smoke.py
        $<TARGET_FILE:altpaper-scene-engine>)
    set_tests_properties(scene_failures PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)
    add_test(NAME scene_attack COMMAND ${ALTPAPER_DBUS_RUN_SESSION} --
        ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_attack_test.py
        $<TARGET_FILE:altpaper-scene-engine>)
    set_tests_properties(scene_attack PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 400)
    add_test(NAME scene_daemon_attack COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_daemon_attack.py
        $<TARGET_FILE:altpaperd> $<TARGET_FILE:altpaper-scene-engine>)
    set_tests_properties(scene_daemon_attack PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
    add_test(NAME scene_audio_stop COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_audio_stop_test.py
        $<TARGET_FILE:altpaperd> $<TARGET_FILE:altpaper-scene-engine>)
    set_tests_properties(scene_audio_stop PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900)
    add_test(NAME scene_audio_attack COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_audio_attack.py
        $<TARGET_FILE:altpaperd> $<TARGET_FILE:altpaper-scene-engine> --cycles 100)
    set_tests_properties(scene_audio_attack PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1200)
  endif()
  add_executable(altpaper-isolated-renderer-cleanup-test
      tests/isolated_renderer_cleanup_test.cpp
      src/renderers/renderer.h
      src/renderers/isolated_renderer.h
      src/renderers/isolated_renderer.cpp
      src/common/wayland_monitor.h
      src/common/wayland_monitor.cpp)
  target_compile_features(altpaper-isolated-renderer-cleanup-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-isolated-renderer-cleanup-test PRIVATE
      altpaper-bridge Qt6::Core Qt6::Gui Qt6::DBus PkgConfig::WAYLAND_CLIENT PkgConfig::XRANDR PkgConfig::X11)
  target_compile_definitions(altpaper-isolated-renderer-cleanup-test PRIVATE
      ALTPAPER_ISOLATED_RENDERER_TESTING=1)
  target_compile_options(altpaper-isolated-renderer-cleanup-test PRIVATE -Wall -Wextra -Wpedantic)
  add_executable(altpaper-scene-session-recovery-test
      tests/scene_session_recovery_test.cpp
      src/renderers/renderer.h
      src/renderers/isolated_renderer.h src/renderers/isolated_renderer.cpp
      src/renderers/renderer_manager.h src/renderers/renderer_manager.cpp
      src/renderers/scene_renderer.h src/renderers/scene_renderer.cpp
      src/renderers/static_image_renderer.h src/renderers/static_image_renderer.cpp
      src/common/wayland_monitor.h src/common/wayland_monitor.cpp)
  target_compile_features(altpaper-scene-session-recovery-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-scene-session-recovery-test PRIVATE
      altpaper-bridge Qt6::Core Qt6::Gui Qt6::DBus PkgConfig::WAYLAND_CLIENT PkgConfig::XRANDR PkgConfig::X11)
  find_program(ALTPAPER_DBUS_RUN_SESSION dbus-run-session)
  if(ALTPAPER_DBUS_RUN_SESSION)
    if(ALTPAPER_ELF_LOADER)
      add_test(NAME scene_session_recovery COMMAND ${ALTPAPER_DBUS_RUN_SESSION} --
          ${ALTPAPER_ELF_LOADER} $<TARGET_FILE:altpaper-scene-session-recovery-test>)
    else()
      add_test(NAME scene_session_recovery COMMAND ${ALTPAPER_DBUS_RUN_SESSION} --
          $<TARGET_FILE:altpaper-scene-session-recovery-test>)
    endif()
    set_tests_properties(scene_session_recovery PROPERTIES TIMEOUT 60)
  endif()
  if(ALTPAPER_ELF_LOADER)
    add_test(NAME isolated_renderer_cleanup
        COMMAND ${ALTPAPER_ELF_LOADER} $<TARGET_FILE:altpaper-isolated-renderer-cleanup-test>)
  else()
    add_test(NAME isolated_renderer_cleanup
        COMMAND $<TARGET_FILE:altpaper-isolated-renderer-cleanup-test>)
  endif()
  add_executable(altpaper-plasma-wallpaper-activator-test
      tests/plasma_wallpaper_activator_test.cpp
      src/daemon/plasma_wallpaper_activator.h
      src/daemon/plasma_wallpaper_activator.cpp)
  target_compile_features(altpaper-plasma-wallpaper-activator-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-plasma-wallpaper-activator-test PRIVATE Qt6::Core Qt6::DBus)
  target_compile_options(altpaper-plasma-wallpaper-activator-test PRIVATE -Wall -Wextra -Wpedantic)
  if(ALTPAPER_ELF_LOADER)
    add_test(NAME plasma_wallpaper_activator
        COMMAND ${ALTPAPER_ELF_LOADER} $<TARGET_FILE:altpaper-plasma-wallpaper-activator-test>)
  else()
    add_test(NAME plasma_wallpaper_activator
        COMMAND $<TARGET_FILE:altpaper-plasma-wallpaper-activator-test>)
  endif()
  add_executable(altpaper-gpu-vendor-test
      tests/gpu_vendor_test.cpp
      src/common/gpu_vendor.h
      src/common/gpu_vendor.cpp)
  target_compile_features(altpaper-gpu-vendor-test PRIVATE cxx_std_20)
  target_link_libraries(altpaper-gpu-vendor-test PRIVATE Qt6::Core)
  target_compile_options(altpaper-gpu-vendor-test PRIVATE -Wall -Wextra -Wpedantic)
  if(ALTPAPER_ELF_LOADER)
    add_test(NAME gpu_vendor
        COMMAND ${ALTPAPER_ELF_LOADER} $<TARGET_FILE:altpaper-gpu-vendor-test>)
  else()
    add_test(NAME gpu_vendor
        COMMAND $<TARGET_FILE:altpaper-gpu-vendor-test>)
    endif()
    add_executable(altpaper-wallpaper-properties-test
        tests/wallpaper_properties_test.cpp
        src/renderers/wallpaper_properties.h)
    target_compile_features(altpaper-wallpaper-properties-test PRIVATE cxx_std_20)
    target_link_libraries(altpaper-wallpaper-properties-test PRIVATE Qt6::Core)
    target_compile_options(altpaper-wallpaper-properties-test PRIVATE -Wall -Wextra -Wpedantic)
    if(ALTPAPER_ELF_LOADER)
      add_test(NAME wallpaper_properties
          COMMAND ${ALTPAPER_ELF_LOADER} $<TARGET_FILE:altpaper-wallpaper-properties-test>)
    else()
      add_test(NAME wallpaper_properties
          COMMAND $<TARGET_FILE:altpaper-wallpaper-properties-test>)
    endif()
  add_test(NAME f1_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f1_integration.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(f1_integration PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME layout_rpc COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/layout_rpc_test.py $<TARGET_FILE:altpaperd>)
  add_test(NAME layout_attack COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/layout_attack_test.py $<TARGET_FILE:altpaperd>)
  add_test(NAME f2_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f2_integration.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(f2_integration PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME f2_renderer_child COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f2_renderer_child.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(f2_renderer_child PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(altpaper-f3-plugin-smoke tests/f3_plugin_smoke.cpp)
  target_compile_features(altpaper-f3-plugin-smoke PRIVATE cxx_std_20)
  target_link_libraries(altpaper-f3-plugin-smoke PRIVATE altpaper-bridge Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml)
  target_compile_definitions(altpaper-f3-plugin-smoke PRIVATE
      ALTPAPER_FRAME_QML_IMPORT_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
      ALTPAPER_FRAME_QML_SOURCE_DIR="${ALTPAPER_FRAME_QML_BUILD_DIR}")
  target_compile_options(altpaper-f3-plugin-smoke PRIVATE -Wall -Wextra -Wpedantic)
  add_dependencies(altpaper-f3-plugin-smoke altpaperframeprovider)
  add_test(NAME f3_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f3_integration.py $<TARGET_FILE:altpaperd> $<TARGET_FILE:altpaper-f3-plugin-smoke>)
  set_tests_properties(f3_integration PROPERTIES SKIP_RETURN_CODE 77)
  if(ALTPAPER_ENABLE_SCENE_ENGINE)
    pkg_check_modules(GLEW REQUIRED IMPORTED_TARGET glew)
    add_executable(altpaper-dmabuf-proof-producer tests/dmabuf_proof_producer.cpp)
    target_compile_features(altpaper-dmabuf-proof-producer PRIVATE cxx_std_20)
    target_link_libraries(altpaper-dmabuf-proof-producer PRIVATE glfw PkgConfig::GLEW PkgConfig::EGL)
  endif()
  add_executable(altpaper-dmabuf-proof-viewer tests/dmabuf_proof_viewer.cpp)
  target_compile_features(altpaper-dmabuf-proof-viewer PRIVATE cxx_std_20)
  target_link_libraries(altpaper-dmabuf-proof-viewer PRIVATE Qt6::Gui Qt6::Quick Qt6::Qml)
  target_compile_definitions(altpaper-dmabuf-proof-viewer PRIVATE
      ALTPAPER_FRAME_QML_IMPORT_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml")
  add_dependencies(altpaper-dmabuf-proof-viewer altpaperframeprovider)
  add_test(NAME f4_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f4_integration.py $<TARGET_FILE:altpaperd> $<TARGET_FILE:altpaper-ui-backend-test>)
  set_tests_properties(f4_integration PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME web_child COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/web_child.py $<TARGET_FILE:altpaperd>)
  add_test(NAME dmabuf_child COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/dmabuf_child.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(dmabuf_child PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME orphan_child COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/orphan_child.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(orphan_child PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME preset_catalog COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/preset_catalog.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(web_child PROPERTIES SKIP_RETURN_CODE 77)
  # Real sound from a private sound server; about 12 minutes.
  add_test(NAME web_audio_attack COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/web_audio_attack.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(web_audio_attack PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1500)
  add_test(NAME web_offline_daemon COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/web_offline_daemon.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(web_offline_daemon PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
  add_test(NAME zero_copy_preview COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/zero_copy_preview_test.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(zero_copy_preview PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(altpaper-color-builder-test tests/color_builder_test.cpp
    third_party/linux-wallpaperengine/src/WallpaperEngine/Data/Builders/ColorBuilder.cpp
    third_party/linux-wallpaperengine/src/WallpaperEngine/Logging/Log.cpp)
  target_include_directories(altpaper-color-builder-test PRIVATE third_party/linux-wallpaperengine/src)
  add_test(NAME color_builder COMMAND altpaper-color-builder-test)
  add_test(NAME pause_rules COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/pause_rules.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(pause_rules PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME pause_attack COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/pause_attack.py $<TARGET_FILE:altpaperd>)
  set_tests_properties(pause_attack PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
  add_test(NAME audio_fps_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_fps_contract.py)
  add_test(NAME web_sandbox_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/web_sandbox_contract.py)
  add_test(NAME ui_preview_cards_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_preview_cards_contract.py)
  add_test(NAME game_pause_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/game_pause_contract.py)
  add_test(NAME gaming_blacklist_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gaming_blacklist_contract.py)
  add_executable(altpaper-ui-backend-test
      tests/ui_backend_test.cpp
      src/ui/rpc_client.h src/ui/rpc_client.cpp
      src/ui/catalog_model.h src/ui/catalog_model.cpp)
  target_compile_features(altpaper-ui-backend-test PRIVATE cxx_std_20)
  target_include_directories(altpaper-ui-backend-test PRIVATE src/ui)
  target_link_libraries(altpaper-ui-backend-test PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::Widgets ZLIB::ZLIB)
  target_compile_definitions(altpaper-ui-backend-test PRIVATE
      DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  add_test(NAME ui_backend COMMAND altpaper-ui-backend-test)
  add_executable(altpaper-ui-page-test
      tests/ui_page_test.cpp
      src/ui/rpc_client.h src/ui/rpc_client.cpp
      src/ui/catalog_model.h src/ui/catalog_model.cpp
      src/ui/altpaper-ui.qrc)
  target_compile_definitions(altpaper-ui-page-test PRIVATE
      DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  target_compile_features(altpaper-ui-page-test PRIVATE cxx_std_20)
  target_include_directories(altpaper-ui-page-test PRIVATE src/ui)
  target_link_libraries(altpaper-ui-page-test PRIVATE
      Qt6::Core Qt6::Gui Qt6::Network Qt6::Widgets Qt6::WebChannel Qt6::WebEngineWidgets ZLIB::ZLIB)
  add_test(NAME ui_page COMMAND altpaper-ui-page-test)
  set_tests_properties(ui_page PROPERTIES TIMEOUT 180)
  find_program(NODE_EXECUTABLE NAMES node nodejs)
  if(NODE_EXECUTABLE)
    add_test(NAME ui_logic COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_logic_test.js)
    add_test(NAME kwin_fullscreen COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/kwin_fullscreen_test.js)
  endif()
  add_test(NAME signal_shutdown_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/signal_shutdown_contract.py)
endif()
