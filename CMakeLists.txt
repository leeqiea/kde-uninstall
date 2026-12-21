cmake_minimum_required(VERSION 3.16)
project(KDE_uninstall LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Core)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/gnome/extension.js"
    "${CMAKE_CURRENT_SOURCE_DIR}/gnome/metadata.json")
file(READ gnome/extension.js GNOME_EXTENSION_JS)
file(READ gnome/metadata.json GNOME_METADATA)
configure_file(gnome/extension_assets.h.in gnome_extension_assets.h @ONLY)

set(REMOVAL_SOURCES
        src/command.cpp
        src/desktop_file.cpp
        src/package_manager.cpp
        src/paths.cpp
        src/string_utils.cpp
)

add_executable(kde-uninstall
    main.cpp
        src/app.cpp
        src/integration.cpp
        src/ui.cpp
    ${REMOVAL_SOURCES}
)

target_include_directories(kde-uninstall PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(kde-uninstall PRIVATE Qt${QT_VERSION_MAJOR}::Core)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(kde-uninstall PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS kde-uninstall RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
    add_executable(removal-tests tests/removal_tests.cpp ${REMOVAL_SOURCES})
    target_include_directories(removal-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(removal-tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME removal-tests COMMAND removal-tests)
    add_test(NAME desktop-removal-tests COMMAND /bin/sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/desktop_removal.sh" $<TARGET_FILE:kde-uninstall>)
    set_tests_properties(desktop-removal-tests PROPERTIES TIMEOUT 15)

    # 在隔离的 /opt 中测试实际删除操作，避免影响已安装的应用。
    find_program(BWRAP_EXECUTABLE bwrap)
    if(BWRAP_EXECUTABLE)
        add_test(NAME opt-removal-tests COMMAND ${BWRAP_EXECUTABLE}
            --ro-bind / / --unshare-user --uid 0 --gid 0
            --tmpfs /opt --tmpfs /tmp --tmpfs /usr/local/bin
            --tmpfs /usr/share/applications --dev /dev --proc /proc
            --setenv KDE_UNINSTALL_TEST_SANDBOX 1
            $<TARGET_FILE:removal-tests> --opt-sandbox)
    endif()
endif()
