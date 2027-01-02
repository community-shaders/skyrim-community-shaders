# Which settings a save writes to the user's file. Plain JSON, without the game.
# Configure with -DCMAKE_PREFIX_PATH=<build>/vcpkg_installed/x64-windows-static-md-release for nlohmann's json.
cmake_minimum_required(VERSION 3.21)
project(SettingsEditsTests LANGUAGES CXX)
enable_testing()
find_package(nlohmann_json CONFIG REQUIRED)
add_executable(SettingsEditsTests SettingsEditsTests.cpp)
target_compile_features(SettingsEditsTests PRIVATE cxx_std_23)
target_include_directories(SettingsEditsTests PRIVATE ../../src)
target_link_libraries(SettingsEditsTests PRIVATE nlohmann_json::nlohmann_json)
add_test(NAME SettingsEditsTests COMMAND SettingsEditsTests)
