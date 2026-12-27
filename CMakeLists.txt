cmake_minimum_required(VERSION 3.22)
project(transmission-lt LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
)
FetchContent_MakeAvailable(nlohmann_json)

add_library(settings src/settings.cpp)
target_include_directories(settings PUBLIC src)
target_link_libraries(settings PUBLIC nlohmann_json::nlohmann_json)

add_executable(transmission-lt src/main.cpp)
target_link_libraries(transmission-lt PRIVATE settings)

enable_testing()
add_executable(settings_test tests/settings_test.cpp)
target_link_libraries(settings_test PRIVATE settings)
add_test(NAME settings_test COMMAND settings_test)
