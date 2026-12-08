cmake_minimum_required(VERSION 3.20)
project(launcher VERSION 0.1.0 LANGUAGES CXX)

add_library(launcher INTERFACE)
add_library(launcher::launcher ALIAS launcher)

target_include_directories(launcher INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(launcher INTERFACE cxx_std_23)

option(LAUNCHER_BUILD_TESTS "Build launcher standalone tests" ON)
if(LAUNCHER_BUILD_TESTS)
    include(CTest)
    enable_testing()
    add_executable(launcher_standalone_tests tests/launcher_tests.cpp)
    target_link_libraries(launcher_standalone_tests PRIVATE launcher::launcher)
    target_compile_features(launcher_standalone_tests PRIVATE cxx_std_23)
    add_test(NAME launcher_standalone_tests COMMAND launcher_standalone_tests)
endif()
