cmake_minimum_required(VERSION 3.20)
project(hip3_feed LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Boost 1.74 REQUIRED)
if(NOT TARGET Boost::system)
  if(TARGET Boost::headers)
    add_library(Boost::system INTERFACE IMPORTED)
    set_target_properties(Boost::system PROPERTIES
      INTERFACE_LINK_LIBRARIES Boost::headers)
  else()
    message(FATAL_ERROR "Boost::headers (or Boost::system) is required")
  endif()
endif()
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(hip3-feed
  src/main.cpp
  src/health.cpp
  src/serve.cpp
  src/upstream.cpp
  src/config.cpp
  src/normalize.cpp)
target_include_directories(hip3-feed PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(hip3-feed PRIVATE
  Boost::system
  OpenSSL::SSL
  OpenSSL::Crypto
  Threads::Threads
  nlohmann_json::nlohmann_json)
target_compile_options(hip3-feed PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(hip3-feed-normalize-test src/normalize_test.cpp src/normalize.cpp)
target_include_directories(hip3-feed-normalize-test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(hip3-feed-normalize-test PRIVATE
  nlohmann_json::nlohmann_json)
add_test(NAME hip3_feed_normalize COMMAND hip3-feed-normalize-test)
