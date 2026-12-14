cmake_minimum_required(VERSION 3.20)

set(DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../deps")
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${DEPS_DIR}/vcpkg/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
endif()
if(NOT DEFINED VCPKG_TARGET_TRIPLET)
    set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "")
endif()

project(KCD2QuickAlchemy LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(spdlog CONFIG REQUIRED)
find_package(boost_container CONFIG REQUIRED)
find_package(minhook CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)

# ---- kcd_re static library from libKCD2 ----
set(RE_ROOT "${DEPS_DIR}/libKCD2")
set(RE_BUILDENV "${RE_ROOT}/.buildenv")

file(GLOB_RECURSE RE_HEADERS "${RE_ROOT}/include/*.h")
file(GLOB_RECURSE RE_SOURCES "${RE_ROOT}/src/*.cpp")

add_library(kcd_re STATIC
    "${RE_BUILDENV}/check_sizes.cpp"
    "${RE_BUILDENV}/CrySDKStubs.cpp"
    ${RE_SOURCES}
    ${RE_HEADERS}
)

target_precompile_headers(kcd_re PRIVATE "${RE_BUILDENV}/PCH.h")
target_compile_definitions(kcd_re PRIVATE
    _ITERATOR_DEBUG_LEVEL=0
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_compile_options(kcd_re PRIVATE /utf-8 /W4 /wd4819 /wd4100 /bigobj)
target_include_directories(kcd_re PUBLIC
    "${RE_ROOT}/include"
    "${RE_ROOT}/include/CryEngine/CryCommon"
)
target_link_libraries(kcd_re PUBLIC Boost::container)

# ---- KCD2QuickAlchemy KCSE plugin DLL ----
file(GLOB_RECURSE PLUGIN_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h")

add_library(KCD2QuickAlchemy SHARED ${PLUGIN_SOURCES})
target_precompile_headers(KCD2QuickAlchemy PRIVATE "${RE_BUILDENV}/PCH.h")

target_compile_definitions(KCD2QuickAlchemy PRIVATE
    _ITERATOR_DEBUG_LEVEL=0
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
target_compile_options(KCD2QuickAlchemy PRIVATE /utf-8 /W4 /wd4819 /wd4100 /bigobj)
target_include_directories(KCD2QuickAlchemy PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${RE_ROOT}/include"
    "${RE_ROOT}/include/CryEngine/CryCommon"
)
target_link_libraries(KCD2QuickAlchemy PRIVATE
    kcd_re
    minhook::minhook
    imgui::imgui
    spdlog::spdlog
    d3d12
    dxgi
    dxguid
    user32
)

set(DIST_PLUGIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../dist/KCD2QuickAlchemy")
add_custom_command(TARGET KCD2QuickAlchemy POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DIST_PLUGIN_DIR}/KCSE/Plugins"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:KCD2QuickAlchemy>" "${DIST_PLUGIN_DIR}/KCSE/Plugins/KCD2QuickAlchemy.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/mod.manifest" "${DIST_PLUGIN_DIR}/mod.manifest"
    COMMENT "Staging KCD2QuickAlchemy to dist/"
)

add_subdirectory("${DEPS_DIR}/KCSE-for-kcd2/.buildenv" "${CMAKE_CURRENT_BINARY_DIR}/kcse")
