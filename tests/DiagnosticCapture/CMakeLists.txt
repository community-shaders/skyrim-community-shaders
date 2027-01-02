# The diagnostic capture's core alone, with a host and threads of the test's: it builds without the game, the renderer and any feature.
# Configure with -DCMAKE_PREFIX_PATH=<build>/vcpkg_installed/x64-windows-static-md-release for nlohmann's json.
cmake_minimum_required(VERSION 3.21)
project(DiagnosticCaptureTests LANGUAGES CXX)
enable_testing()
find_package(nlohmann_json CONFIG REQUIRED)
file(GLOB CORE CONFIGURE_DEPENDS ../../src/Diagnostics/Capture/*.cpp)
add_executable(DiagnosticCaptureTests CaptureTests.cpp ${CORE})
target_compile_features(DiagnosticCaptureTests PRIVATE cxx_std_23)
target_compile_definitions(
    DiagnosticCaptureTests
    PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE
)
target_include_directories(
    DiagnosticCaptureTests
    PRIVATE ../../src/Diagnostics/Capture
)
target_link_libraries(
    DiagnosticCaptureTests
    PRIVATE nlohmann_json::nlohmann_json
)
add_test(NAME DiagnosticCaptureTests COMMAND DiagnosticCaptureTests)
# A section that stays on after a cancel is found, so the checks for that can fail.
add_test(NAME DiagnosticCaptureLeakIsFound COMMAND DiagnosticCaptureTests leak)
