cmake_minimum_required(VERSION 3.20)

project(boterm VERSION 1.1.1 LANGUAGES CXX)

# NDEBUG：关闭 HuxerUI 的 DEBUG 角标与性能浮层（debug 构建默认开启）
add_compile_definitions(NDEBUG)

if (NOT HUXERUI_ROOT_DIR)
    message(FATAL_ERROR "HUXERUI_ROOT_DIR is required (path to the HuxerUI checkout)")
endif ()
file(TO_CMAKE_PATH "${HUXERUI_ROOT_DIR}" HUXERUI_ROOT_DIR)

# NDK r28 hides std::stop_token behind the experimental-library switch.
add_compile_definitions(_LIBCPP_ENABLE_EXPERIMENTAL)

set(HUXERUI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(HUXERUI_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(HUXERUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(HUXERUI_BUILD_TESTING_LIBRARY OFF CACHE BOOL "" FORCE)
set(HUXERUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(HUXERUI_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(HUXERUI_ENABLE_PROFILING OFF CACHE BOOL "" FORCE)
add_subdirectory("${HUXERUI_ROOT_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/huxerui" EXCLUDE_FROM_ALL)

file(GLOB_RECURSE BOTERM_UI_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
)

set(BOTERM_APP_ARGUMENTS)
if (ANDROID AND HUXERUI_ANDROID_RESOURCE_OUTPUT_ROOT)
    list(APPEND BOTERM_APP_ARGUMENTS
            RESOURCE_OUTPUT_DIRECTORY
            "${HUXERUI_ANDROID_RESOURCE_OUTPUT_ROOT}/${ANDROID_ABI}"
    )
endif ()

# 应用库 libboterm.so：C++ UI（HuxerUI 合成）+ JNI 桥，静态链接 HuxerUI。
# Java 壳在 BotermApplication 里 System.loadLibrary("boterm")。
huxerui_add_app(boterm
        SOURCES ${BOTERM_UI_SOURCES}
        BUNDLE_NAME "boterm"
        BUNDLE_IDENTIFIER "com.boterm.app"
        ${BOTERM_APP_ARGUMENTS}
)

target_include_directories(boterm PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

if (ANDROID)
    target_link_libraries(boterm PRIVATE dl android log c++experimental)
endif ()

target_compile_definitions(boterm PRIVATE
        BOTERM_VERSION="1.1.2"
)
