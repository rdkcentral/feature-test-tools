cmake_minimum_required(VERSION 3.16)
project(softmic-daemon LANGUAGES C CXX)

find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(NOPOLL REQUIRED IMPORTED_TARGET nopoll)
pkg_check_modules(WPEFRAMEWORKCOM REQUIRED IMPORTED_TARGET WPEFrameworkCOM)
pkg_check_modules(WPEFRAMEWORKWEBSOCKET REQUIRED IMPORTED_TARGET WPEFrameworkWebSocket)

add_executable(softmic-daemon
    src/main.cpp
)

target_compile_features(softmic-daemon PRIVATE cxx_std_14)
target_compile_options(softmic-daemon PRIVATE -Wall -Wextra -Werror)
target_link_libraries(softmic-daemon PRIVATE
    PkgConfig::NOPOLL
    PkgConfig::WPEFRAMEWORKCOM
    PkgConfig::WPEFRAMEWORKWEBSOCKET
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

install(TARGETS softmic-daemon RUNTIME DESTINATION bin)
install(FILES config/softmic.json DESTINATION etc/softmic)
install(FILES systemd/softmic-daemon.service DESTINATION lib/systemd/system)
