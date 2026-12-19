cmake_minimum_required(VERSION 3.21)
project(jemmina LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The Wayland surface of a window is reached through Qt's platform interface,
# a private header: the build is tied to the Qt it was made against, as a
# package's is anyway.
set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 REQUIRED COMPONENTS Core Gui GuiPrivate Network Qml Quick QuickControls2 DBus Test)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

# The protocol libraries are the ones Remmina uses, so a server that works
# there works here.
pkg_check_modules(VNC REQUIRED IMPORTED_TARGET libvncclient)
pkg_check_modules(RDP REQUIRED IMPORTED_TARGET freerdp3 freerdp-client3 winpr3)
pkg_check_modules(SECRET REQUIRED IMPORTED_TARGET libsecret-1)
pkg_check_modules(APPLEHP_DEPS REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale libva libdrm)
# A Mac's video is drawn from the GPU's own buffers through EGL, and its sound
# is played through PipeWire.
pkg_check_modules(MAC_MEDIA REQUIRED IMPORTED_TARGET egl libpipewire-0.3)

# The Wayland protocol that has the compositor leave its shortcuts to the
# remote desktop. Qt has no API for it, so its client code is generated here.
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_get_variable(wayland_protocols wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(inhibit_xml
  "${wayland_protocols}/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml")
set(inhibit_out "${CMAKE_BINARY_DIR}/wayland")
set(inhibit_header "${inhibit_out}/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h")
set(inhibit_code "${inhibit_out}/keyboard-shortcuts-inhibit-unstable-v1-protocol.c")
add_custom_command(
  OUTPUT "${inhibit_header}" "${inhibit_code}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${inhibit_out}"
  COMMAND "${WAYLAND_SCANNER}" client-header "${inhibit_xml}" "${inhibit_header}"
  COMMAND "${WAYLAND_SCANNER}" private-code "${inhibit_xml}" "${inhibit_code}"
  DEPENDS "${inhibit_xml}"
  VERBATIM)

# macOS High Performance screen sharing comes from remmina-plugin-applehp: its
# Go bridge and its decoder are built from that checkout as they are, without
# the GTK plugin around them.
set(APPLEHP_DIR "${CMAKE_SOURCE_DIR}/../remmina-plugin-applehp" CACHE PATH
  "A checkout of remmina-plugin-applehp")
if(NOT EXISTS "${APPLEHP_DIR}/go/bridge.go")
  message(FATAL_ERROR "remmina-plugin-applehp not found at ${APPLEHP_DIR}; pass -DAPPLEHP_DIR=<checkout>")
endif()
find_program(GO_EXECUTABLE NAMES go HINTS "$ENV{HOME}/.local/go/bin" /usr/local/go/bin REQUIRED)

set(applehp_out "${CMAKE_BINARY_DIR}/applehp")
set(applehp_archive "${applehp_out}/libapplehp_bridge.a")
add_custom_command(
  OUTPUT "${applehp_archive}" "${applehp_out}/libapplehp_bridge.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${applehp_out}"
  COMMAND "${CMAKE_COMMAND}" -E env CGO_ENABLED=1 CGO_CFLAGS=-fPIC
    "${GO_EXECUTABLE}" build -buildmode=c-archive -o "${applehp_archive}" .
  WORKING_DIRECTORY "${APPLEHP_DIR}/go"
  DEPENDS "${APPLEHP_DIR}/go/go.mod" "${APPLEHP_DIR}/go/go.sum" "${APPLEHP_DIR}/go/bridge.go"
    "${APPLEHP_DIR}/go/bridge_types.h"
  COMMENT "Building the macOS screen sharing bridge"
  VERBATIM)
add_custom_target(applehp_bridge_build DEPENDS "${applehp_archive}")

add_library(applehp STATIC "${APPLEHP_DIR}/src/decoder.c" "${APPLEHP_DIR}/src/keymap.c")
set_target_properties(applehp PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
  AUTOMOC OFF AUTORCC OFF)
target_include_directories(applehp PUBLIC "${APPLEHP_DIR}/src" "${APPLEHP_DIR}/go" "${applehp_out}")
target_link_libraries(applehp PUBLIC "${applehp_archive}" PkgConfig::APPLEHP_DEPS Threads::Threads m)
add_dependencies(applehp applehp_bridge_build)

# Omarchy's remote desktop protocol (omacom/gliff), built as a Rust static
# library with a C ABI, alongside the Go bridge for macOS above.
find_program(CARGO_EXECUTABLE NAMES cargo HINTS "$ENV{HOME}/.cargo/bin" REQUIRED)
set(gliff_dir "${CMAKE_SOURCE_DIR}/gliff")
set(gliff_target_dir "${CMAKE_BINARY_DIR}/gliff/target")
set(gliff_archive "${gliff_target_dir}/release/libgliff_bridge.a")
file(GLOB_RECURSE gliff_rust_sources CONFIGURE_DEPENDS "${gliff_dir}/src/*.rs")
add_custom_command(
  OUTPUT "${gliff_archive}"
  COMMAND "${CMAKE_COMMAND}" -E env "CARGO_TARGET_DIR=${gliff_target_dir}"
    "${CARGO_EXECUTABLE}" build --release --manifest-path "${gliff_dir}/Cargo.toml" --locked
  DEPENDS "${gliff_dir}/Cargo.toml" "${gliff_dir}/Cargo.lock" ${gliff_rust_sources}
  COMMENT "Building the Omarchy (gliff) protocol bridge"
  VERBATIM)
add_custom_target(gliff_bridge_build DEPENDS "${gliff_archive}")

add_library(gliff_bridge INTERFACE)
target_include_directories(gliff_bridge INTERFACE "${gliff_dir}/include")
target_link_libraries(gliff_bridge INTERFACE "${gliff_archive}" Threads::Threads "${CMAKE_DL_LIBS}" m)
add_dependencies(gliff_bridge gliff_bridge_build)

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB jemmina_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM jemmina_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(jemmina_core STATIC ${jemmina_sources} "${inhibit_header}" "${inhibit_code}")
set_source_files_properties("${inhibit_header}" "${inhibit_code}" PROPERTIES SKIP_AUTOGEN ON)
target_include_directories(jemmina_core PUBLIC src PRIVATE "${inhibit_out}")
target_link_libraries(jemmina_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::GuiPrivate Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus
  PkgConfig::VNC PkgConfig::RDP PkgConfig::SECRET PkgConfig::WAYLAND PkgConfig::MAC_MEDIA applehp gliff_bridge)
target_compile_options(jemmina_core PUBLIC -Wall -Wextra)

add_executable(jemmina src/main.cpp src/resources.qrc)
target_link_libraries(jemmina PRIVATE jemmina_core)

# The tests load the real Main.qml, so they carry the resources too, and
# reach a VNC server of their own through libvncserver.
enable_testing()
pkg_check_modules(VNCSERVER REQUIRED IMPORTED_TARGET libvncserver)
add_executable(jemmina_tests tests/jemmina_tests.cpp src/resources.qrc)
target_link_libraries(jemmina_tests PRIVATE jemmina_core Qt6::Test PkgConfig::VNCSERVER)
add_executable(fakevnc tests/fakevnc.c)
target_link_libraries(fakevnc PRIVATE PkgConfig::VNCSERVER)
set_target_properties(fakevnc PROPERTIES AUTOMOC OFF AUTORCC OFF)
add_dependencies(jemmina_tests fakevnc)
add_test(NAME jemmina_tests COMMAND jemmina_tests)
set_tests_properties(jemmina_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
add_test(NAME gliff_bridge_tests
  COMMAND "${CMAKE_COMMAND}" -E env "CARGO_TARGET_DIR=${gliff_target_dir}"
    "${CARGO_EXECUTABLE}" test --manifest-path "${gliff_dir}/Cargo.toml" --locked)

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS jemmina RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/jemmina.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/jemmina.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/jemmina)
