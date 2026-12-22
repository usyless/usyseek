cmake_minimum_required(VERSION 3.28)
project(usyseek_tests LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

set(USYSEEK_TEST_SQLITE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/sqlite3-src")
if(NOT EXISTS "${USYSEEK_TEST_SQLITE_DIR}/sqlite3.c")
    include(FetchContent)
    FetchContent_Declare(
        sqlite3
        URL "https://sqlite.org/2026/sqlite-amalgamation-3540100.zip"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(sqlite3)
    set(USYSEEK_TEST_SQLITE_DIR "${sqlite3_SOURCE_DIR}")
endif()

add_library(usyseek_tests_sqlite3 STATIC "${USYSEEK_TEST_SQLITE_DIR}/sqlite3.c")
set_target_properties(usyseek_tests_sqlite3 PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_include_directories(usyseek_tests_sqlite3 SYSTEM PUBLIC "${USYSEEK_TEST_SQLITE_DIR}")
target_compile_definitions(usyseek_tests_sqlite3 PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
    SQLITE_DQS=0
)
if(MSVC)
    target_compile_options(usyseek_tests_sqlite3 PRIVATE /W0)
endif()

set(USYSEEK_TEST_USYLIBPP_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/usylibpp-src/include")
if(NOT EXISTS "${USYSEEK_TEST_USYLIBPP_INCLUDE_DIR}/usylibpp/strings.hpp")
    include(FetchContent)
    FetchContent_Declare(
        usylibpp
        GIT_REPOSITORY https://github.com/usyless/usylibpp.git
        GIT_TAG main
        GIT_SHALLOW TRUE
        EXCLUDE_FROM_ALL
        SYSTEM
    )
    FetchContent_MakeAvailable(usylibpp)
    set(USYSEEK_TEST_USYLIBPP_INCLUDE_DIR "${usylibpp_SOURCE_DIR}/include")
endif()

set(USYSEEK_TEST_ORT_INCLUDE_DIR "")
set(USYSEEK_TEST_ORT_LIB "")
set(USYSEEK_TEST_ORT_DLL "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/onnxruntime-build/onnxruntime.lib"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/onnxruntime-src/include/onnxruntime/core/session/onnxruntime_cxx_api.h")
    set(USYSEEK_TEST_ORT_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/onnxruntime-src/include/onnxruntime/core/session")
    set(USYSEEK_TEST_ORT_LIB "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/onnxruntime-build/onnxruntime.lib")
    set(USYSEEK_TEST_ORT_DLL "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/onnxruntime-build/onnxruntime.dll")
else()
    file(GLOB _ort_candidates "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/onnxruntime-*/onnxruntime-win-x64-*")
    if(_ort_candidates)
        list(GET _ort_candidates 0 _ort_prebuilt)
        set(USYSEEK_TEST_ORT_INCLUDE_DIR "${_ort_prebuilt}/include")
        set(USYSEEK_TEST_ORT_LIB "${_ort_prebuilt}/lib/onnxruntime.lib")
        set(USYSEEK_TEST_ORT_DLL "${_ort_prebuilt}/lib/onnxruntime.dll")
    endif()
endif()

file(GLOB test_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp")
foreach(src IN LISTS test_sources)
    get_filename_component(name "${src}" NAME_WE)
    if(name STREQUAL "ort_optimize_test" AND NOT EXISTS "${USYSEEK_TEST_ORT_LIB}")
        continue()
    endif()
    add_executable(${name} "${src}")
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../include")
    target_include_directories(${name} SYSTEM PRIVATE "${USYSEEK_TEST_USYLIBPP_INCLUDE_DIR}")
    if(name STREQUAL "tag_store_test")
        target_link_libraries(${name} PRIVATE usyseek_tests_sqlite3)
    elseif(name STREQUAL "ort_optimize_test")
        target_include_directories(${name} SYSTEM PRIVATE "${USYSEEK_TEST_ORT_INCLUDE_DIR}")
        target_link_libraries(${name} PRIVATE "${USYSEEK_TEST_ORT_LIB}")
        add_custom_command(TARGET ${name} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${USYSEEK_TEST_ORT_DLL}"
                "$<TARGET_FILE_DIR:${name}>/onnxruntime.dll"
        )
    endif()
    add_test(NAME ${name} COMMAND ${name})
endforeach()
