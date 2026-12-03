cmake_minimum_required(VERSION 3.20)
project(minillama_cpp VERSION 0.2.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_definitions(CPPHTTPLIB_THREAD_POOL_COUNT=16)

if (WIN32)
    add_compile_definitions(
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
    )
endif()

set(MINILLAMA_LIB_SOURCES
    src/config.cpp
    src/hw.cpp
    src/net.cpp
    src/models.cpp
    src/engines.cpp
    src/sd_convert.cpp
    src/embedded_python.cpp
    src/comfy.cpp
    src/lan.cpp
    src/server.cpp
    src/tray.cpp
    src/cli.cpp
)

if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/dashboard.html")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/assets/dashboard.html" MINILLAMA_DASHBOARD_HEX HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," MINILLAMA_DASHBOARD_BYTE_LIST "${MINILLAMA_DASHBOARD_HEX}")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/embedded_dashboard.hpp"
        "#pragma once\nstatic constexpr unsigned char kEmbeddedDashboardBytes[] = { ${MINILLAMA_DASHBOARD_BYTE_LIST} 0x00 };\n")
    add_compile_definitions(MINILLAMA_HAS_EMBEDDED_DASHBOARD=1)
endif()

add_library(minillama_core STATIC ${MINILLAMA_LIB_SOURCES})
target_include_directories(minillama_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_include_directories(minillama_core SYSTEM PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty
)

if (WIN32)
    target_link_libraries(minillama_core PUBLIC
        ws2_32
        winhttp
        bcrypt
        dxgi
        shell32
        advapi32
        ole32
        user32
        gdi32
        iphlpapi
    )
else()
    find_package(Threads REQUIRED)
    target_link_libraries(minillama_core PUBLIC Threads::Threads)
    if (NOT APPLE)
        target_link_libraries(minillama_core PUBLIC ${CMAKE_DL_LIBS})
    endif()
endif()

if (MINGW OR CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(minillama_core PRIVATE
        -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
    )
endif()

if (WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/installer/app_icon.rc")
    set(MINILLAMA_ICON_RC "${CMAKE_CURRENT_SOURCE_DIR}/installer/app_icon.rc")
else()
    set(MINILLAMA_ICON_RC "")
endif()

add_executable(minillama src/main.cpp ${MINILLAMA_ICON_RC})
target_link_libraries(minillama PRIVATE minillama_core)
if (MINGW)
    target_link_options(minillama PRIVATE -static-libgcc -static-libstdc++ -static -lpthread)
endif()

if (WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/desktop_app_win.cpp")
    add_executable(minillama-app WIN32 src/desktop_app_win.cpp ${MINILLAMA_ICON_RC})
    target_compile_definitions(minillama-app PRIVATE UNICODE _UNICODE)
    target_link_libraries(minillama-app PRIVATE ole32 shell32 advapi32 user32 gdi32 dwmapi winhttp)
    if (MSVC)
        target_compile_options(minillama-app PRIVATE /O2 /W4)
        target_link_options(minillama-app PRIVATE /ENTRY:wWinMainCRTStartup)
    else()
        target_compile_options(minillama-app PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
        if (MINGW)
            target_link_options(minillama-app PRIVATE -municode -static-libgcc -static-libstdc++ -static -lpthread)
        endif()
    endif()
endif()

add_executable(test_minillama_cpp tests/test_minillama_cpp.cpp)
target_link_libraries(test_minillama_cpp PRIVATE minillama_core)
if (MINGW)
    target_link_options(test_minillama_cpp PRIVATE -static-libgcc -static-libstdc++ -static -lpthread)
endif()

if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/installer/packer.cpp")
    add_executable(minillama_packer installer/packer.cpp)
    if (MSVC)
        target_compile_options(minillama_packer PRIVATE /O2 /W4)
    else()
        target_compile_options(minillama_packer PRIVATE -O2 -Wall -Wextra)
    endif()
    if (MINGW)
        target_link_options(minillama_packer PRIVATE -static-libgcc -static-libstdc++ -static -lpthread)
    endif()

    if (WIN32)
        add_executable(minillama_installer_stub WIN32 installer/installer_main.cpp ${MINILLAMA_ICON_RC})
        target_compile_definitions(minillama_installer_stub PRIVATE UNICODE _UNICODE)
        if (MSVC)
            target_compile_options(minillama_installer_stub PRIVATE /O2 /W4)
            target_link_options(minillama_installer_stub PRIVATE /ENTRY:mainCRTStartup)
        else()
            target_compile_options(minillama_installer_stub PRIVATE -O2 -Wall -Wextra)
        endif()
        target_link_libraries(minillama_installer_stub PRIVATE ole32 shell32 advapi32 user32 gdi32 dwmapi comctl32)
        if (MINGW)
            target_link_options(minillama_installer_stub PRIVATE -static-libgcc -static-libstdc++ -static -lpthread)
        endif()
    elseif (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/installer/installer_unix.cpp")
        add_executable(minillama_installer_unix_stub installer/installer_unix.cpp)
        target_include_directories(minillama_installer_unix_stub SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty)
        target_compile_options(minillama_installer_unix_stub PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
        target_link_libraries(minillama_installer_unix_stub PRIVATE Threads::Threads)
    endif()
endif()
