cmake_minimum_required(VERSION 3.20)

project(cmdline LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23 CACHE STRING "C++ standard to use")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(
    CMDLINE_WARNINGS_AS_ERRORS
    "Treat cmdline project warnings as errors"
    OFF)

option(
    CMDLINE_BUILD_FUZZERS
    "Build libFuzzer targets for the parsing and diagnostic paths (clang only)"
    OFF)

find_package(fmt REQUIRED CONFIG)

# Below C++23 the library needs the TartanLlama expected polyfill. Probing for
# it here turns a wall of template errors deep in a translation unit into one
# actionable configure-time message.
if(CMAKE_CXX_STANDARD LESS 23)
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR})
    check_cxx_source_compiles(
        "#include \"internal/cmdline_error.h\"
         int main() { return 0; }"
        CMDLINE_HAS_USABLE_EXPECTED)
    unset(CMAKE_REQUIRED_INCLUDES)

    if(NOT CMDLINE_HAS_USABLE_EXPECTED)
        message(
            FATAL_ERROR
            "cmdline needs std::expected or the TartanLlama expected polyfill "
            "when building below C++23. Put the polyfill at tl/expected.hpp or "
            "expected.hpp next to cmdline.h, or build as C++23 or later. "
            "See README.md.")
    endif()
endif()

add_custom_target(
    copy_compile_commands ALL
    COMMAND ${CMAKE_COMMAND} -E create_symlink
    ${CMAKE_BINARY_DIR}/compile_commands.json
    ${CMAKE_SOURCE_DIR}/compile_commands.json
    COMMENT "Symlinking compile_commands.json to source root"
    VERBATIM)

set(
    CMDLINE_FORMAT_FILES
    cmdline.h
    example.cc
    internal/cmdline_check.h
    internal/cmdline_error.h
    internal/cmdline_faces.h
    internal/cmdline_match.h
    internal/cmdline_model.h
    internal/cmdline_parse.h
    internal/cmdline_print.h
    internal/cmdline_rules.h
    internal/cmdline_typed.h
    internal/cmdline_types.h
    internal/cmdline_utils.h
    tests/cmdline_parser_test.cc
    tests/cmdline_test.cc
    tests/cmdline_test_helpers.h
    tests/compile_fail/dash_only_option_accessor.cc
    tests/compile_fail/int_invalid_default.cc
    tests/compile_fail/invalid_spec_numeric_accessor.cc
    tests/compile_fail/type_only_invalid_spec.cc
    tests/compile_fail/unknown_option_accessor.cc
    tests/compile_fail/uint_invalid_default.cc
    tests/fuzz/fuzz_argv.cc
    tests/fuzz/fuzz_diagnostics.cc)

find_program(CLANG_FORMAT_EXE NAMES clang-format-20)

if(CLANG_FORMAT_EXE)
    add_custom_target(
        format-check
        COMMAND ${CLANG_FORMAT_EXE} --dry-run --Werror ${CMDLINE_FORMAT_FILES}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        VERBATIM)
else()
    add_custom_target(
        format-check
        COMMAND ${CMAKE_COMMAND} -E echo "clang-format-20 was not found"
        COMMAND ${CMAKE_COMMAND} -E false
        VERBATIM)
endif()

# The library is POSIX-only: cmdline_print.h reaches for <unistd.h>, isatty, and
# getenv to decide on color, so there are no MSVC warning flags here.
function(cmdline_enable_warnings target)
    target_compile_options(
        ${target}
        PRIVATE
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Wall>
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Wextra>
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Wpedantic>)

    if(CMDLINE_WARNINGS_AS_ERRORS)
        target_compile_options(
            ${target}
            PRIVATE
            $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Werror>)
    endif()
endfunction()

add_library(cmdline INTERFACE)
target_include_directories(cmdline INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(cmdline INTERFACE fmt::fmt)
target_compile_features(cmdline INTERFACE cxx_std_20)

add_executable(example example.cc)
target_link_libraries(example PRIVATE cmdline)
cmdline_enable_warnings(example)

# The fuzzers assert invariants rather than only looking for crashes, because
# the failures worth catching here are wrong columns and unbounded work, not
# segfaults. They need clang for libFuzzer.
#
# Note that GCC's -fsanitize=undefined instruments code reached during constant
# evaluation, so parsing a spec stops being a constant expression and the build
# fails outright. GCC's -fsanitize=address is fine on its own, and clang is fine
# with either.
if(CMDLINE_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "CMDLINE_BUILD_FUZZERS requires clang for libFuzzer")
    endif()

    foreach(fuzz_name IN ITEMS diagnostics argv)
        add_executable(fuzz_${fuzz_name} tests/fuzz/fuzz_${fuzz_name}.cc)
        target_link_libraries(fuzz_${fuzz_name} PRIVATE cmdline)
        target_compile_options(
            fuzz_${fuzz_name}
            PRIVATE -g -fsanitize=fuzzer,address,undefined
            -fno-sanitize-recover=all)
        target_link_options(
            fuzz_${fuzz_name}
            PRIVATE -fsanitize=fuzzer,address,undefined)
    endforeach()
endif()

include(CTest)
if(BUILD_TESTING)
    find_package(GTest REQUIRED CONFIG)
    include(GoogleTest)

    add_executable(
        cmdline_tests
        tests/cmdline_parser_test.cc
        tests/cmdline_test.cc)
    target_link_libraries(
        cmdline_tests
        PRIVATE
        cmdline
        GTest::gtest
        GTest::gtest_main)
    cmdline_enable_warnings(cmdline_tests)

    gtest_discover_tests(cmdline_tests)

    get_target_property(
        CMDLINE_FMT_INCLUDE_DIRS fmt::fmt INTERFACE_INCLUDE_DIRECTORIES)
    if(NOT CMDLINE_FMT_INCLUDE_DIRS)
        set(CMDLINE_FMT_INCLUDE_DIRS "")
    endif()

    # The optional fourth argument names a pattern the diagnostic must not
    # contain, used to pin that one root cause did not cascade.
    function(add_cmdline_compile_fail_test name source regex)
        set(forbid "")
        if(ARGC GREATER 3)
            set(forbid "${ARGV3}")
        endif()

        add_test(
            NAME ${name}
            COMMAND
            ${CMAKE_COMMAND}
            -DCXX=${CMAKE_CXX_COMPILER}
            -DSTANDARD=${CMAKE_CXX_STANDARD}
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -DSOURCE=${source}
            "-DINCLUDE_DIRS=${CMDLINE_FMT_INCLUDE_DIRS}"
            "-DREGEX=${regex}"
            "-DFORBID=${forbid}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/expect_compile_fail.cmake)
    endfunction()

    if(CMAKE_CXX_STANDARD GREATER_EQUAL 23)
        add_cmdline_compile_fail_test(
            CmdlineCompileFail.IntInvalidDefault
            tests/compile_fail/int_invalid_default.cc
            "[Ii]nvalid command-line specification")
        add_cmdline_compile_fail_test(
            CmdlineCompileFail.UintInvalidDefault
            tests/compile_fail/uint_invalid_default.cc
            "[Ii]nvalid command-line specification")
        add_cmdline_compile_fail_test(
            CmdlineCompileFail.TypeOnlyInvalidSpec
            tests/compile_fail/type_only_invalid_spec.cc
            "[Ii]nvalid command-line specification")
        add_cmdline_compile_fail_test(
            CmdlineCompileFail.UnknownOptionAccessor
            tests/compile_fail/unknown_option_accessor.cc
            "unknown option accessor")
        add_cmdline_compile_fail_test(
            CmdlineCompileFail.DashOnlyOptionAccessor
            tests/compile_fail/dash_only_option_accessor.cc
            "unknown option accessor")
        add_cmdline_compile_fail_test(
            CmdlineCompileFail.InvalidSpecNumericAccessor
            tests/compile_fail/invalid_spec_numeric_accessor.cc
            "[Ii]nvalid command-line specification"
            "ambiguous")
    endif()
endif()
