find_package(PNG REQUIRED)
find_package(JPEG REQUIRED)
find_package(GIF REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WEBP REQUIRED IMPORTED_TARGET libwebp)
find_package(Qt6 REQUIRED COMPONENTS Core Gui Pdf)
find_package(ZLIB REQUIRED)
pkg_check_modules(OPENH264 REQUIRED IMPORTED_TARGET openh264)
find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
find_package(pugixml REQUIRED)
pkg_check_modules(MINIZIP REQUIRED IMPORTED_TARGET minizip)
pkg_check_modules(XLSXWRITER REQUIRED IMPORTED_TARGET xlsxwriter)
pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)
pkg_check_modules(LOA_SURFACES_HTTPLIB REQUIRED IMPORTED_TARGET cpp-httplib)
# The Rust `remote-video` feature: the hub codes live surfaces as video for network viewers.
option(LOA_SURFACES_REMOTE_VIDEO "Build the surface hub's remote video (Rust feature remote-video)" OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  pkg_check_modules(XCB REQUIRED IMPORTED_TARGET xcb)
endif()

add_library(loa_surfaces STATIC
  src/pixels.cpp
  src/proto.cpp
  src/video.cpp
  src/vnc.cpp
  src/browser/cdp.cpp
  src/browser/chrome.cpp
  src/browser/error.cpp
  src/browser/input.cpp
  src/browser/keys.cpp
  src/browser/process.cpp
  src/browser/server.cpp
  src/browser/structured.cpp
  src/browser/x11.cpp
  src/browser/xvfb.cpp
  src/hub/dom.cpp
  src/hub/endpoint.cpp
  src/hub/error.cpp
  src/hub/mcp.cpp
  src/hub/mcp_surface.cpp
  src/hub/service.cpp
  src/hub/tools.cpp
  src/docs/docx.cpp
  src/docs/format.cpp
  src/docs/images.cpp
  src/docs/ooxml.cpp
  src/docs/pdf.cpp
  src/docs/pptx.cpp
  src/docs/raster.cpp
  src/docs/server.cpp
  src/docs/xlsx.cpp)
add_library(loa::surfaces ALIAS loa_surfaces)
loa_proto(loa_surfaces proto/surface.proto)
target_include_directories(loa_surfaces PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(loa_surfaces PUBLIC loa::contracts loa::core loa::mcp loa::runtime pugixml::pugixml
  PRIVATE PNG::PNG JPEG::JPEG GIF::GIF PkgConfig::WEBP Qt6::Pdf Qt6::Gui ZLIB::ZLIB OpenSSL::Crypto PkgConfig::OPENH264 PkgConfig::MINIZIP
    PkgConfig::LOA_SURFACES_HTTPLIB PkgConfig::LWS)
if(LOA_SURFACES_REMOTE_VIDEO)
  target_sources(loa_surfaces PRIVATE src/hub/video.cpp)
  target_compile_definitions(loa_surfaces PUBLIC LOA_SURFACES_REMOTE_VIDEO)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(loa_surfaces PRIVATE PkgConfig::XCB)
endif()
# Only src/docs/pdf.cpp includes Qt; keep moc and friends off the rest.
set_target_properties(loa_surfaces PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

loa_add_test(surfaces
  SOURCES
    tests/proto_test.cpp
  LINK loa::surfaces PkgConfig::LOA_PROTOBUF_LITE)
target_compile_definitions(loa_surfaces_tests PRIVATE LOA_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures")
