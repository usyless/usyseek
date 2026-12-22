cmake_minimum_required(VERSION 3.31...4.4.2)

set(CMAKE_EXPORT_NO_PACKAGE_REGISTRY ON CACHE BOOL "" FORCE)
set(CMAKE_FIND_USE_PACKAGE_REGISTRY OFF CACHE BOOL "" FORCE)

project(
    usyseek
    VERSION 0.6.8
    LANGUAGES C CXX RC
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose the type of build." FORCE)
endif()

include(CMakeDependentOption)
include(FetchContent)

##### Options
option(USYSEEK_USE_INTERPROCEDURAL_OPTIMIZATION "Enable FLTO/LTCG" ON)
cmake_dependent_option(USYSEEK_USE_STATIC_MSVCRT
    "Use the static release/debug MSVCRT - or set the flag yourself before including the project" ON
    "MSVC" OFF
)

macro(set_tracked_cache_version VAR_NAME DEFAULT_VAL DOCSTRING)
    if(NOT "${${VAR_NAME}_LAST_DEFAULT}" STREQUAL "${DEFAULT_VAL}")
        set(${VAR_NAME} "${DEFAULT_VAL}" CACHE STRING "${DOCSTRING}" FORCE)
        set(${VAR_NAME}_LAST_DEFAULT "${DEFAULT_VAL}" CACHE INTERNAL "Tracks default change for ${VAR_NAME}")
    else()
        set(${VAR_NAME} "${DEFAULT_VAL}" CACHE STRING "${DOCSTRING}")
    endif()
endmacro()

set_tracked_cache_version(USYSEEK_USYLIBPP_VERSION "main" "usylibpp git tag/branch")
set_tracked_cache_version(USYSEEK_ORT_VERSION "1.32.0" "onnxruntime release")

# Status Reports
if(WIN32)
    message(STATUS "[${PROJECT_NAME}] Using static MSVCRT: ${USYSEEK_USE_STATIC_MSVCRT} (USYSEEK_USE_STATIC_MSVCRT)")
endif()
message(STATUS "[${PROJECT_NAME}] Using interprocedural optimization: ${USYSEEK_USE_INTERPROCEDURAL_OPTIMIZATION} (USYSEEK_USE_INTERPROCEDURAL_OPTIMIZATION)")

if(USYSEEK_USE_STATIC_MSVCRT)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(USYSEEK_USE_INTERPROCEDURAL_OPTIMIZATION)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

set(USYSEEK_DEPS_DIR "${CMAKE_BINARY_DIR}/_deps")
set(USYSEEK_BIN_DIR "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${USYSEEK_BIN_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${USYSEEK_BIN_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${USYSEEK_BIN_DIR}")

##### ONNX Runtime (CPU, minimal source build) - text tower in the search UI + ONNX->ORT optimization
FetchContent_Declare(
    onnxruntime
    GIT_REPOSITORY https://github.com/microsoft/onnxruntime.git
    GIT_TAG "v${USYSEEK_ORT_VERSION}"
    GIT_SHALLOW TRUE
    GIT_SUBMODULES ""
)
cmake_policy(PUSH)
cmake_policy(SET CMP0169 OLD)
FetchContent_GetProperties(onnxruntime)
if(NOT onnxruntime_POPULATED)
    FetchContent_Populate(onnxruntime)
endif()
cmake_policy(POP)

set(ORT_SOURCE_DIR "${onnxruntime_SOURCE_DIR}")
set(ORT_INCLUDE_DIR "${ORT_SOURCE_DIR}/include/onnxruntime/core/session")
set(ORT_BUILD_DIR "${USYSEEK_DEPS_DIR}/onnxruntime-build")
set(ORT_DLL "${ORT_BUILD_DIR}/onnxruntime.dll")
set(ORT_IMPLIB "${ORT_BUILD_DIR}/onnxruntime.lib")
set(ORT_RUNTIME_DLL "${USYSEEK_BIN_DIR}/onnxruntime.dll")

set(ORT_CMAKE_ARGS
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
    -DCMAKE_POLICY_DEFAULT_CMP0069=NEW
    -DCMAKE_POLICY_DEFAULT_CMP0091=NEW
    -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=${USYSEEK_USE_INTERPROCEDURAL_OPTIMIZATION}
    -Donnxruntime_ENABLE_LTO=${USYSEEK_USE_INTERPROCEDURAL_OPTIMIZATION}
    -Donnxruntime_BUILD_SHARED_LIB=ON
    -Donnxruntime_BUILD_UNIT_TESTS=OFF
    -Donnxruntime_BUILD_OPSCHEMA_LIB=OFF
    -Donnxruntime_ENABLE_PYTHON=OFF
    -Donnxruntime_USE_TELEMETRY=OFF
    -Donnxruntime_USE_KLEIDIAI=OFF
    -Donnxruntime_USE_FULL_PROTOBUF=OFF
    -Donnxruntime_DISABLE_CONTRIB_OPS=OFF
    -Donnxruntime_DISABLE_ML_OPS=ON
    -Donnxruntime_DISABLE_GENERATION_OPS=ON
    -Donnxruntime_DISABLE_RTTI=ON
    -Donnxruntime_DISABLE_EXCEPTIONS=ON
    -Donnxruntime_DISABLE_STRING_TYPE=ON
    -Donnxruntime_DISABLE_SPARSE_TENSORS=ON
    -Donnxruntime_DISABLE_OPTIONAL_TYPE=ON
    -Donnxruntime_DISABLE_FLOAT4_TYPES=ON
    -Donnxruntime_DISABLE_FLOAT8_TYPES=ON
    -Donnxruntime_DISABLE_DEVICE_DISCOVERY=ON
    -Donnxruntime_DISABLE_STREAM=ON
)
if(USYSEEK_USE_STATIC_MSVCRT)
    list(APPEND ORT_CMAKE_ARGS
        -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
        -DONNX_USE_MSVC_STATIC_RUNTIME=ON
        -Dprotobuf_MSVC_STATIC_RUNTIME=ON
        -DABSL_MSVC_STATIC_RUNTIME=ON
    )
endif()

# Stamp file tracks version + configure flags so ORT only rebuilds when they change.
set(ORT_CONFIG_STAMP "${ORT_BUILD_DIR}/ort_config.stamp")
set(_ort_config_content "version=${USYSEEK_ORT_VERSION}\ngenerator=${CMAKE_GENERATOR}\nargs=${ORT_CMAKE_ARGS}\n")
set(_ort_config_changed TRUE)
if(EXISTS "${ORT_CONFIG_STAMP}")
    file(READ "${ORT_CONFIG_STAMP}" _ort_existing_config)
    if("${_ort_existing_config}" STREQUAL "${_ort_config_content}")
        set(_ort_config_changed FALSE)
    endif()
endif()
if(_ort_config_changed)
    file(MAKE_DIRECTORY "${ORT_BUILD_DIR}")
    file(WRITE "${ORT_CONFIG_STAMP}" "${_ort_config_content}")
endif()

add_custom_command(
    OUTPUT "${ORT_DLL}" "${ORT_IMPLIB}" "${ORT_RUNTIME_DLL}"
    COMMAND "${CMAKE_COMMAND}" -S "${ORT_SOURCE_DIR}/cmake" -B "${ORT_BUILD_DIR}" -G "${CMAKE_GENERATOR}" ${ORT_CMAKE_ARGS}
    COMMAND "${CMAKE_COMMAND}" --build "${ORT_BUILD_DIR}" --target onnxruntime --parallel
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${USYSEEK_BIN_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${ORT_DLL}" "${ORT_RUNTIME_DLL}"
    DEPENDS "${ORT_CONFIG_STAMP}"
    COMMENT "Building minimal onnxruntime.dll (v${USYSEEK_ORT_VERSION})..."
    USES_TERMINAL
    VERBATIM
)
add_custom_target(onnxruntime_build DEPENDS "${ORT_DLL}" "${ORT_IMPLIB}" "${ORT_RUNTIME_DLL}")
add_library(onnxruntime SHARED IMPORTED GLOBAL)
set_target_properties(onnxruntime PROPERTIES
    IMPORTED_LOCATION "${ORT_DLL}"
    IMPORTED_IMPLIB "${ORT_IMPLIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${ORT_INCLUDE_DIR}"
)
add_dependencies(onnxruntime onnxruntime_build)

##### Rust cdylib (qdrant-edge + tokenizers + resvg)
find_program(CARGO_EXECUTABLE cargo REQUIRED)
set(RUST_DIR "${PROJECT_SOURCE_DIR}/rust")
set(RUST_TARGET_DIR "${CMAKE_BINARY_DIR}/rust_target")
set(RUST_DLL "${RUST_TARGET_DIR}/release/usyseek_rust.dll")
set(RUST_IMPLIB "${RUST_TARGET_DIR}/release/usyseek_rust.dll.lib")
set(RUST_RUNTIME_DLL "${USYSEEK_BIN_DIR}/usyseek_rust.dll")
set(RUST_DEPENDS
    "${RUST_DIR}/Cargo.toml"
    "${RUST_DIR}/Cargo.lock"
    "${RUST_DIR}/.cargo/config.toml"
    "${RUST_DIR}/build.rs"
    "${RUST_DIR}/src/lib.rs"
    "${RUST_DIR}/src/svg.rs"
    "${PROJECT_SOURCE_DIR}/resources/app.rc"
    "${PROJECT_SOURCE_DIR}/resources/resource.h"
)
add_custom_command(
    OUTPUT "${RUST_DLL}" "${RUST_IMPLIB}" "${RUST_RUNTIME_DLL}"
    COMMAND "${CARGO_EXECUTABLE}" build --release --lib --manifest-path "${RUST_DIR}/Cargo.toml" --target-dir "${RUST_TARGET_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${USYSEEK_BIN_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${RUST_DLL}" "${RUST_RUNTIME_DLL}"
    DEPENDS ${RUST_DEPENDS}
    WORKING_DIRECTORY "${RUST_DIR}"
    COMMENT "Building usyseek_rust.dll (qdrant-edge + tokenizers + resvg)..."
    VERBATIM
)
add_custom_target(usyseek_rust_build DEPENDS "${RUST_DLL}" "${RUST_IMPLIB}" "${RUST_RUNTIME_DLL}")
add_library(usyseek_rust SHARED IMPORTED GLOBAL)
set_target_properties(usyseek_rust PROPERTIES
    IMPORTED_LOCATION "${RUST_DLL}"
    IMPORTED_IMPLIB "${RUST_IMPLIB}"
)
add_dependencies(usyseek_rust usyseek_rust_build)

##### FetchContent dependencies
set(USYLIBPP_ENABLE_WINDOWS ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_WINDOWS_UNICODE ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_WIL ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_WINDOWS_IMAGING ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_TASK_DIALOG_DARK_MODE ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_HTTP ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_UPDATER ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_UI ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_WINTOAST OFF CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_VOIDTOOLS_EVERYTHING OFF CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_VOIDTOOLS_EVERYTHING3 ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_EVERYTHING_EXE ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_SQLITE ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_MIMALLOC ON CACHE BOOL "" FORCE)
set(USYLIBPP_ENABLE_GLAZE ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    usylibpp
    GIT_REPOSITORY https://github.com/usyless/usylibpp.git
    GIT_TAG "${USYSEEK_USYLIBPP_VERSION}"
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
    SYSTEM
)
FetchContent_MakeAvailable(usylibpp)

##### Common compile settings
foreach(_part IN ITEMS MAJOR MINOR PATCH TWEAK)
    if(DEFINED PROJECT_VERSION_${_part} AND NOT "${PROJECT_VERSION_${_part}}" STREQUAL "")
        set(USYSEEK_VERSION_${_part} "${PROJECT_VERSION_${_part}}")
    else()
        set(USYSEEK_VERSION_${_part} 0)
    endif()
endforeach()
set(USYSEEK_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
configure_file("${PROJECT_SOURCE_DIR}/resources/version.h.in" "${USYSEEK_GENERATED_DIR}/usyseek_version.h" @ONLY)

add_library(usyseek_common INTERFACE)
target_include_directories(usyseek_common INTERFACE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/resources"
    "${USYSEEK_GENERATED_DIR}"
)
target_include_directories(usyseek_common SYSTEM INTERFACE "${PROJECT_SOURCE_DIR}/3rdparty")
target_link_libraries(usyseek_common INTERFACE usylibpp::usylibpp version)
target_compile_definitions(usyseek_common INTERFACE
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    $<$<CONFIG:Release>:NDEBUG>
)
if(MSVC)
    target_compile_options(usyseek_common INTERFACE
        /EHsc
        /W4
        /permissive-
        /Zc:__cplusplus
        /Zc:preprocessor
        /utf-8
        /bigobj
        $<$<CONFIG:Debug>:/Zi /Od>
        $<$<CONFIG:Release>:/O2 /Ob2 /Oi /Gy /Gw>
    )
    target_link_options(usyseek_common INTERFACE
        $<$<CONFIG:Debug>:/DEBUG>
        $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>
    )
endif()

##### usyseek.exe - launcher (tray, hotkey, process supervision)
add_executable(usyseek WIN32
    src/launcher.cpp
    resources/app.rc
    resources/app.manifest
)
set_target_properties(usyseek PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(usyseek PRIVATE usyseek_common shell32 user32 ole32)

##### usyseek-ui.exe - search pill + settings (Direct2D, ONNX Runtime text tower)
add_executable(usyseek-ui WIN32
    src/ui.cpp
    resources/app.rc
    resources/app.manifest
)
set_target_properties(usyseek-ui PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_compile_definitions(usyseek-ui PRIVATE USYSEEK_TARGET_UI)
target_include_directories(usyseek-ui SYSTEM PRIVATE "${ORT_INCLUDE_DIR}")
target_link_libraries(usyseek-ui PRIVATE
    usyseek_common
    usyseek_rust
    onnxruntime
    d2d1 dwrite d3d11 d3dcompiler dxgi dxguid dcomp dwmapi windowscodecs mfplat mfuuid
    shell32 shlwapi shcore ole32 oleaut32 user32 gdi32 imm32 uxtheme propsys winhttp version comdlg32 bcrypt
)

##### usyseek-indexer.exe - scanning + embedding (Everything, WIC, Media Foundation, shared-memory Python worker)
set(USYSEEK_RES_DIR "${PROJECT_SOURCE_DIR}/resources")
configure_file("${PROJECT_SOURCE_DIR}/resources/indexer.rc.in" "${CMAKE_BINARY_DIR}/indexer.rc" @ONLY)
add_executable(usyseek-indexer
    src/indexer.cpp
    "${CMAKE_BINARY_DIR}/indexer.rc"
    resources/app.manifest
)
set_target_properties(usyseek-indexer PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_compile_definitions(usyseek-indexer PRIVATE USYSEEK_TARGET_INDEXER)
target_include_directories(usyseek-indexer SYSTEM PRIVATE "${ORT_INCLUDE_DIR}")
target_link_libraries(usyseek-indexer PRIVATE
    usyseek_common
    usyseek_rust
    onnxruntime
    windowscodecs mfplat mfreadwrite mfuuid propsys
    shell32 shlwapi ole32 oleaut32 user32
)

##### Runtime layout next to the executables
add_custom_target(usyseek_runtime ALL
    DEPENDS usyseek_rust_build onnxruntime_build
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${USYSEEK_BIN_DIR}/python"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PROJECT_SOURCE_DIR}/python/usyseek_vision.py" "${USYSEEK_BIN_DIR}/python/usyseek_vision.py"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PROJECT_SOURCE_DIR}/python/mistral_contrastive.py" "${USYSEEK_BIN_DIR}/python/mistral_contrastive.py"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PROJECT_SOURCE_DIR}/python/requirements.txt" "${USYSEEK_BIN_DIR}/python/requirements.txt"
    VERBATIM
)
