add_library(loa_session STATIC src/plan.cpp src/session.cpp)
add_library(loa::session ALIAS loa_session)
target_include_directories(loa_session PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_session PUBLIC loa::bus loa::contracts loa::core loa::runtime PRIVATE loa::settings)

if(NOT DEFINED LOA_CORE_TESTKIT OR LOA_CORE_TESTKIT)
  loa_add_test(session SOURCES tests/session_test.cpp LINK loa::session loa::core_testkit)
endif()
