cmake_minimum_required(VERSION 3.20)
project(KeyboardLocker)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/out)

# Clean output directory before building to remove stale files
file(REMOVE_RECURSE "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")

# Find dependencies provided by vcpkg (via vcpkg.cmake)
find_package(websocketpp CONFIG REQUIRED)
find_package(asio CONFIG REQUIRED)
find_package(Threads REQUIRED)

# set up Keyboardlocker.exe target
# WIN32 keeps the executable in the GUI subsystem so launching it does not
# create a console window
add_executable(KeyboardLocker WIN32)
target_sources(KeyboardLocker PRIVATE src/KeyboardLocker.cpp res/KeyboardLocker.rc)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/vendor/traypp ${CMAKE_CURRENT_BINARY_DIR}/traypp)
target_link_libraries(KeyboardLocker PRIVATE websocketpp::websocketpp asio::asio Threads::Threads tray winmm.lib ws2_32.lib mswsock.lib)
target_compile_definitions(KeyboardLocker PRIVATE ASIO_STANDALONE _WEBSOCKETPP_CPP11_THREAD_)

# produce a standalone executable with the MinGW toolchain
if(MINGW)
    target_link_options(KeyboardLocker PRIVATE -static)
endif()

target_compile_features(KeyboardLocker PUBLIC cxx_std_17)
set_target_properties(KeyboardLocker PROPERTIES CMAKE_CXX_STANDARD 17)
set_target_properties(KeyboardLocker PROPERTIES CMAKE_CXX_EXTENSIONS Off)
set_target_properties(KeyboardLocker PROPERTIES CMAKE_CXX_STANDARD_REQUIRED On)