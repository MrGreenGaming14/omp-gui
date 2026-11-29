find_package(tomlplusplus REQUIRED)
find_package(yaml-cpp REQUIRED)

add_library(loa_settings STATIC
  src/settings.cpp
  src/yaml.cpp
  src/models.cpp
  src/screen.cpp
  src/workflows.cpp)
add_library(loa::settings ALIAS loa_settings)
target_include_directories(loa_settings PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_settings PUBLIC loa::runtime PRIVATE tomlplusplus::tomlplusplus yaml-cpp::yaml-cpp)

loa_add_test(settings
  SOURCES
    tests/config_test.cpp
    tests/yaml_test.cpp
    tests/omp_test.cpp
    tests/workflows_test.cpp
  LINK loa::settings)
