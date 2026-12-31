cmake_minimum_required(VERSION 3.24)
project(nghttp2_cpp LANGUAGES C CXX)

include(FetchContent)
include(GNUInstallDirs)
FetchContent_Declare(nghttp2
    GIT_REPOSITORY https://github.com/nghttp2/nghttp2.git
    GIT_TAG        v1.72.0 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    GIT_SUBMODULES "" # they are for its programs and tests
    SOURCE_SUBDIR  none # not its CMake project: that one looks for OpenSSL, libev and others, and adds a target "check"
)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(nghttp2 tl_expected span_lite)

# nghttp2ver.h, as upstream's CMake makes it.
file(STRINGS ${nghttp2_SOURCE_DIR}/CMakeLists.txt version REGEX "^project\\(nghttp2 VERSION")
if(NOT version MATCHES "VERSION ([0-9]+)[.]([0-9]+)[.]([0-9]+)")
    message(FATAL_ERROR "no version number in ${nghttp2_SOURCE_DIR}/CMakeLists.txt")
endif()
set(PACKAGE_VERSION ${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3})
math(EXPR PACKAGE_VERSION_NUM "(${CMAKE_MATCH_1} << 16) + (${CMAKE_MATCH_2} << 8) + ${CMAKE_MATCH_3}" OUTPUT_FORMAT HEXADECIMAL)
set(generated ${CMAKE_CURRENT_BINARY_DIR}/generated)
configure_file(${nghttp2_SOURCE_DIR}/lib/includes/nghttp2/nghttp2ver.h.in ${generated}/nghttp2/nghttp2ver.h @ONLY)

# The library only. The macros are those of upstream's config.h that lib/ reads; they choose the clock behind its
# limits against floods (without them: time(), which jumps when the system's clock is set).
file(GLOB nghttp2_lib CONFIGURE_DEPENDS ${nghttp2_SOURCE_DIR}/lib/*.c)
add_library(nghttp2_static STATIC ${nghttp2_lib})
target_include_directories(nghttp2_static PUBLIC
    $<BUILD_INTERFACE:${nghttp2_SOURCE_DIR}/lib/includes>
    $<BUILD_INTERFACE:${generated}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/nghttp2_cpp>)
target_compile_definitions(nghttp2_static
    PUBLIC NGHTTP2_STATICLIB NGHTTP2_NO_SSIZE_T # MSVC has no ssize_t; the functions with it are deprecated
    PRIVATE BUILDING_NGHTTP2)
if(WIN32)
    target_compile_definitions(nghttp2_static PRIVATE HAVE_WINDOWS_H HAVE_GETTICKCOUNT64 $<$<BOOL:${MSVC}>:ssize_t=int>)
else()
    target_compile_definitions(nghttp2_static PRIVATE
        HAVE_ARPA_INET_H HAVE_NETINET_IN_H HAVE_CLOCK_GETTIME HAVE_DECL_CLOCK_MONOTONIC=1)
endif()
# As upstream: its asserts stay in every build type.
foreach(type RELEASE MINSIZEREL RELWITHDEBINFO)
    string(REGEX REPLACE "(^| )[/-]D *NDEBUG($| )" " " CMAKE_C_FLAGS_${type} "${CMAKE_C_FLAGS_${type}}")
endforeach()

add_library(nghttp2_cpp INTERFACE)
add_library(nghttp2_cpp::nghttp2_cpp ALIAS nghttp2_cpp) # same name as after find_package
target_include_directories(nghttp2_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # nghttp2_cpp/ first: our nghttp2/nghttp2.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/nghttp2_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(nghttp2_cpp INTERFACE nghttp2_static)
target_compile_features(nghttp2_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(nghttp2_cpp CONFIG) + nghttp2_cpp::nghttp2_cpp.
install(FILES include/nghttp2.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# nghttp2.h, the library and the stand-ins in subdirectories, so they never overwrite another
# package's copy of the same files (a system nghttp2 installs nghttp2/nghttp2.h too).
install(FILES ${nghttp2_SOURCE_DIR}/lib/includes/nghttp2/nghttp2.h ${generated}/nghttp2/nghttp2ver.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nghttp2_cpp/nghttp2)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nghttp2_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nghttp2_cpp/nonstd)
install(TARGETS nghttp2_cpp nghttp2_static EXPORT nghttp2_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/nghttp2_cpp)
install(EXPORT nghttp2_cpp-targets NAMESPACE nghttp2_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nghttp2_cpp)
install(FILES cmake/nghttp2_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nghttp2_cpp)

enable_testing()
add_executable(nghttp2_test test/nghttp2_test.cpp)
target_link_libraries(nghttp2_test PRIVATE nghttp2_cpp)
add_test(NAME nghttp2_test COMMAND nghttp2_test)
