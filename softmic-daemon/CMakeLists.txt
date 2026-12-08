cmake_minimum_required(VERSION 3.16)
project(softmic-daemon LANGUAGES C CXX)

find_package(OpenSSL REQUIRED)

find_library(WPEFRAMEWORK_COM_LIBRARY WPEFrameworkCOM)
find_library(WPEFRAMEWORK_WEBSOCKET_LIBRARY WPEFrameworkWebSocket)

if(NOT WPEFRAMEWORK_COM_LIBRARY OR NOT WPEFRAMEWORK_WEBSOCKET_LIBRARY)
    message(FATAL_ERROR "softmic-daemon requires WPEFrameworkCOM and WPEFrameworkWebSocket")
endif()

add_executable(softmic-daemon
    src/main.cpp
)

target_compile_features(softmic-daemon PRIVATE cxx_std_14)
target_compile_options(softmic-daemon PRIVATE -Wall -Wextra -Werror)
target_include_directories(softmic-daemon PRIVATE
    ${CMAKE_SYSROOT}/usr/include/nopoll
    ${CMAKE_SYSROOT}/usr/include
)
target_link_libraries(softmic-daemon PRIVATE
    nopoll
    ${WPEFRAMEWORK_COM_LIBRARY}
    ${WPEFRAMEWORK_WEBSOCKET_LIBRARY}
    OpenSSL::SSL
    OpenSSL::Crypto
    pthread
)

install(TARGETS softmic-daemon RUNTIME DESTINATION bin)
install(FILES config/softmic.json DESTINATION etc/softmic)
install(FILES systemd/softmic-daemon.service DESTINATION lib/systemd/system)
