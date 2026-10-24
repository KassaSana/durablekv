cmake_minimum_required(VERSION 3.25)
project(DurableKV LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DURABLEKV_BUILD_TESTS "Build the test suite" ON)
option(DURABLEKV_BUILD_BENCHMARKS "Build the benchmark driver" ON)
option(DURABLEKV_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(DURABLEKV_TSAN "Build with ThreadSanitizer (for the concurrency phase)" OFF)

if(DURABLEKV_SANITIZE AND DURABLEKV_TSAN)
  message(FATAL_ERROR "ASan and TSan cannot be combined; pick one.")
endif()

# Sanitizers apply to everything (including GoogleTest) so instrumentation is consistent.
if(DURABLEKV_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()
if(DURABLEKV_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

# Strict warnings for project code only (not third-party). -Wconversion is deliberate:
# silent integer narrowing in length fields is a classic storage-engine bug.
add_library(durablekv_warnings INTERFACE)
target_compile_options(durablekv_warnings INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror)

# The library is built from whatever lives in src/. Until you add a .cpp file it is
# header-only (INTERFACE) so the project still configures.
file(GLOB_RECURSE DURABLEKV_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/src/*.cpp)
if(DURABLEKV_SOURCES)
  add_library(durablekv STATIC ${DURABLEKV_SOURCES})
  target_include_directories(durablekv PUBLIC ${PROJECT_SOURCE_DIR}/include
                                       PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(durablekv PRIVATE durablekv_warnings)
else()
  add_library(durablekv INTERFACE)
  target_include_directories(durablekv INTERFACE ${PROJECT_SOURCE_DIR}/include)
endif()

if(DURABLEKV_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(DURABLEKV_BUILD_BENCHMARKS)
  add_subdirectory(benchmarks)
endif()

add_subdirectory(tools)
