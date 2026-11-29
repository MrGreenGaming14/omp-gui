add_library(loa_models STATIC src/service.cpp)
add_library(loa::models ALIAS loa_models)
target_include_directories(loa_models PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_models PUBLIC loa::settings loa::contracts loa::runtime PRIVATE loa::harness)

loa_add_test(models SOURCES tests/service_test.cpp LINK loa::models)

# Kept only so cpp/app's test target still configures; remove once app tests stop linking it.
add_library(loa_models_testing INTERFACE)
add_library(loa::models_testing ALIAS loa_models_testing)
target_link_libraries(loa_models_testing INTERFACE loa::models)
