cmake_minimum_required(VERSION 3.16)
project(cpp_heartbeat_monitor VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(HB_BUILD_TESTS "Build unit and integration tests" ON)
option(HB_SANITIZE "Enable AddressSanitizer + UndefinedBehaviorSanitizer" OFF)

find_package(Threads REQUIRED)

add_library(hb_core STATIC
  src/monitor.cpp
  src/thread_pool.cpp
  src/http.cpp
  src/api.cpp
)
target_include_directories(hb_core PUBLIC include)
target_link_libraries(hb_core PUBLIC Threads::Threads)
target_compile_options(hb_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(hb_server src/main.cpp)
target_link_libraries(hb_server PRIVATE hb_core)
target_compile_options(hb_server PRIVATE -Wall -Wextra -Wpedantic)

if(HB_SANITIZE)
  target_compile_options(hb_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(hb_core PUBLIC -fsanitize=address,undefined)
endif()

if(HB_BUILD_TESTS)
  enable_testing()
  find_package(GTest REQUIRED)
  add_executable(hb_tests
    tests/test_monitor.cpp
    tests/test_thread_pool.cpp
    tests/test_http.cpp
    tests/test_api.cpp
    tests/test_server.cpp
  )
  target_link_libraries(hb_tests PRIVATE hb_core GTest::gtest_main)
  target_compile_options(hb_tests PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME hb_tests COMMAND hb_tests)
endif()