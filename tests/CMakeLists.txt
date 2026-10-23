include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

# Every tests/<name>_test.cpp becomes its own executable <name>_test.
# Add a file, re-run the build, and it is picked up automatically.
file(GLOB DURABLEKV_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp)
foreach(test_source IN LISTS DURABLEKV_TEST_SOURCES)
  get_filename_component(test_name ${test_source} NAME_WE)
  add_executable(${test_name} ${test_source})
  target_link_libraries(${test_name} PRIVATE durablekv durablekv_warnings GTest::gtest_main)
  target_include_directories(${test_name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
  gtest_discover_tests(${test_name})
endforeach()
