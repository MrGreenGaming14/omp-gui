find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Svg)
find_package(PkgConfig REQUIRED)
find_package(tomlplusplus REQUIRED)
pkg_check_modules(VTERM REQUIRED IMPORTED_TARGET vterm)
pkg_check_modules(MD4C REQUIRED IMPORTED_TARGET md4c)
option(LOA_REMOTE_VIDEO "Build the surface launcher's live video toggle" OFF)

# The whole GUI: one library with a directory per feature under `cpp/ui`, so tests drive the same
# code as `loa-qt`.
set(LOA_UI "${CMAKE_CURRENT_SOURCE_DIR}/../ui")
file(GLOB LOA_UI_SOURCES CONFIGURE_DEPENDS "${LOA_UI}/*/*.cpp" "${LOA_UI}/*/*.hpp")
list(FILTER LOA_UI_SOURCES EXCLUDE REGEX "/ui/tests/")
list(SORT LOA_UI_SOURCES)
add_library(loa_ui STATIC ${LOA_UI_SOURCES})
set_target_properties(loa_ui PROPERTIES AUTOMOC ON)
# `p2p::Node` and `SurfaceHub` have members named `emit`: Qt's keywords stay off (Q_EMIT, Q_SIGNALS).
target_compile_definitions(loa_ui PUBLIC QT_NO_KEYWORDS)
target_include_directories(loa_ui PUBLIC "${LOA_UI}")
target_link_libraries(loa_ui
  PUBLIC loa::bus loa::contracts loa::core loa::harness loa::mcp loa::models loa::p2p loa::projects loa::remote
         loa::runtime loa::sandbox loa::session loa::settings loa::surfaces loa::trust loa::updater
         Qt6::Core Qt6::Gui Qt6::Widgets
  PRIVATE Qt6::Svg tomlplusplus::tomlplusplus PkgConfig::VTERM PkgConfig::MD4C)
file(GLOB LOA_UI_ICONS CONFIGURE_DEPENDS RELATIVE "${LOA_UI}/kit" "${LOA_UI}/kit/icons/*.svg" "${LOA_UI}/kit/themes/*.toml")
qt_add_resources(loa_ui "loa_ui_resources" PREFIX "/loa" BASE "${LOA_UI}/kit"
  FILES ${LOA_UI_ICONS})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The desktop light/dark preference through the freedesktop portal; notifications through libnotify.
  find_package(Qt6 REQUIRED COMPONENTS DBus)
  pkg_check_modules(LIBNOTIFY REQUIRED IMPORTED_TARGET libnotify)
  target_link_libraries(loa_ui PRIVATE Qt6::DBus PkgConfig::LIBNOTIFY)
  target_compile_definitions(loa_ui PRIVATE LOA_KIT_DBUS)
endif()
if(UNIX)
  target_link_libraries(loa_ui PRIVATE util)
endif()
if(LOA_REMOTE_VIDEO)
  target_compile_definitions(loa_ui PUBLIC LOA_REMOTE_VIDEO)
endif()

add_executable(loa-qt src/main.cpp)
set_target_properties(loa-qt PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(loa-qt PRIVATE loa_ui)
# Local sandbox tasks need the exec stub next to the app.
add_dependencies(loa-qt loa-sandbox-stub)

file(GLOB LOA_UI_TESTS CONFIGURE_DEPENDS "${LOA_UI}/tests/*.cpp" "${LOA_UI}/tests/support/*.cpp")
if(LOA_UI_TESTS)
  loa_add_test(ui SOURCES ${LOA_UI_TESTS} LINK loa_ui)
  target_include_directories(loa_ui_tests PRIVATE "${LOA_UI}/tests")
  set_tests_properties(loa_ui_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Theme lint: no colour or size literals outside the theme files in cpp/ui and cpp/app.
add_test(NAME loa_ui_lint_literals COMMAND "${CMAKE_SOURCE_DIR}/scripts/lint-ui-literals.sh"
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
set_tests_properties(loa_ui_lint_literals PROPERTIES ENVIRONMENT "LINT_ENFORCE=1")
