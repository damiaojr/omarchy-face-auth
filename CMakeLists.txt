cmake_minimum_required(VERSION 3.20)
project(omarchy-face-auth VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(ONNXRUNTIME REQUIRED IMPORTED_TARGET libonnxruntime)
find_library(PAM_LIBRARY pam REQUIRED)
find_library(PAM_MISC_LIBRARY pam_misc REQUIRED)

add_library(omarchy_face_warnings INTERFACE)
target_compile_options(omarchy_face_warnings INTERFACE -Wall -Wextra -Werror)

add_library(omarchy_face_core STATIC
    src/core/json.cpp
    src/core/ip3y.cpp
    src/core/lid.cpp
    src/core/camera.cpp
    src/core/vision.cpp
    src/core/store.cpp
    src/core/protocol.cpp
)
target_include_directories(omarchy_face_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(omarchy_face_core
    PUBLIC
        omarchy_face_warnings
        PkgConfig::ONNXRUNTIME
        Threads::Threads
)

add_library(omarchy_face_daemon_lib STATIC
    src/daemon/server.cpp
)
target_include_directories(omarchy_face_daemon_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(omarchy_face_daemon_lib
    PUBLIC
        omarchy_face_core
        omarchy_face_warnings
)

add_executable(omarchy-faced
    src/daemon/main.cpp
)
target_link_libraries(omarchy-faced
    PRIVATE
        omarchy_face_daemon_lib
        omarchy_face_warnings
)

add_executable(omarchy-face-ctl
    src/cli/main.cpp
)
target_link_libraries(omarchy-face-ctl
    PRIVATE
        omarchy_face_core
        omarchy_face_warnings
)

# Pure C11 PAM shared module: links ONLY libpam + libc (zero C++ / ONNX Runtime).
add_library(pam_omarchy_face SHARED
    src/pam/pam_omarchy_face.c
)
set_target_properties(pam_omarchy_face PROPERTIES
    PREFIX ""
    POSITION_INDEPENDENT_CODE ON
    LINKER_LANGUAGE C
)
target_compile_options(pam_omarchy_face PRIVATE -Wall -Wextra -Werror -fPIC)
target_link_libraries(pam_omarchy_face PRIVATE ${PAM_LIBRARY})

# Standalone real-libpam CLI test harness for QA against /etc/pam.d/omarchy-face-test.
add_executable(omarchy-face-pam-test
    tests/pam_harness.c
)
target_compile_options(omarchy-face-pam-test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(omarchy-face-pam-test PRIVATE ${PAM_LIBRARY} ${PAM_MISC_LIBRARY})

include(CTest)
if(BUILD_TESTING)
    function(add_face_test name src)
        add_executable(${name} ${src})
        target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(${name} PRIVATE omarchy_face_core omarchy_face_warnings)
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    add_face_test(test_json tests/test_json.cpp)
    add_face_test(test_ip3y tests/test_ip3y.cpp)
    add_face_test(test_lid tests/test_lid.cpp)

    add_face_test(test_vision tests/test_vision.cpp)
    target_compile_definitions(test_vision PRIVATE
        OMARCHY_TEST_MODELS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/models"
    )

    add_face_test(test_store tests/test_store.cpp)

    add_executable(test_daemon tests/test_daemon.cpp)
    target_include_directories(test_daemon PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(test_daemon PRIVATE omarchy_face_daemon_lib omarchy_face_warnings)
    target_compile_definitions(test_daemon PRIVATE
        OMARCHY_TEST_MODELS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/models"
        OMARCHY_TEST_CLI_BIN="$<TARGET_FILE:omarchy-face-ctl>"
    )
    add_dependencies(test_daemon omarchy-face-ctl)
    add_test(NAME test_daemon COMMAND test_daemon)

    add_executable(test_pam
        tests/test_pam.c
        src/pam/pam_omarchy_face.c
    )
    target_compile_options(test_pam PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(test_pam PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_definitions(test_pam PRIVATE
        OMARCHY_PAM_MODULE_PATH="$<TARGET_FILE:pam_omarchy_face>"
    )
    add_dependencies(test_pam pam_omarchy_face)
    add_test(NAME test_pam COMMAND test_pam)
endif()
