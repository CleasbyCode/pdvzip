cmake_minimum_required(VERSION 3.20)

# Take the version from version.h so build metadata matches what the program reports.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/version.h")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/version.h" PDVZIP_VERSION_LINE
  REGEX "^constexpr std::string_view PDVZIP_VERSION = \"[0-9.]+\";")
if(NOT PDVZIP_VERSION_LINE MATCHES "\"([0-9.]+)\"")
  message(FATAL_ERROR "Could not read PDVZIP_VERSION from version.h.")
endif()
project(pdvzip VERSION ${CMAKE_MATCH_1} LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "pdvzip requires Linux.")
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
  message(FATAL_ERROR "pdvzip requires GCC 14 or newer.")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18)
  message(FATAL_ERROR "pdvzip requires Clang 18 or newer with libstdc++ 14 or newer.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(PDVZIP_OPT_LEVEL "-O3" CACHE STRING "Optimization flag for pdvzip")
set_property(CACHE PDVZIP_OPT_LEVEL PROPERTY STRINGS -O0 -O1 -O2 -O3 -Og -Os -Oz)
if(NOT PDVZIP_OPT_LEVEL MATCHES "^-O(0|1|2|3|g|s|z)$")
  message(FATAL_ERROR "Unsupported PDVZIP_OPT_LEVEL: ${PDVZIP_OPT_LEVEL}")
endif()

set(PDVZIP_FORTIFY_LEVEL "3" CACHE STRING "_FORTIFY_SOURCE level")
set_property(CACHE PDVZIP_FORTIFY_LEVEL PROPERTY STRINGS 2 3)
if(NOT PDVZIP_FORTIFY_LEVEL MATCHES "^[23]$")
  message(FATAL_ERROR "PDVZIP_FORTIFY_LEVEL must be 2 or 3.")
endif()

option(PDVZIP_ENABLE_LTO "Enable link-time optimization for the release binary" ON)

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
find_path(LIBDEFLATE_INCLUDE_DIR libdeflate.h)
find_library(LIBDEFLATE_LIBRARY NAMES deflate)
if(NOT LIBDEFLATE_INCLUDE_DIR OR NOT LIBDEFLATE_LIBRARY)
  message(FATAL_ERROR "libdeflate was not found. Install its development files (libdeflate-dev on Debian or Ubuntu).")
endif()

add_executable(pdvzip
  main.cpp
  display_info.cpp
  program_args.cpp
  file_io.cpp
  binary_utils.cpp
  crc32.cpp
  image_processing.cpp
  image_resize.cpp
  png_zlib.cpp
  archive_analysis.cpp
  user_input.cpp
  script_builder.cpp
  script_text_builder.cpp
  polyglot_assembly.cpp
  lodepng/lodepng.cpp
)

include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-march=native" PDVZIP_HAS_MARCH_NATIVE)
if(PDVZIP_HAS_MARCH_NATIVE)
  set(PDVZIP_CPU_FLAG "-march=native")
else()
  set(PDVZIP_CPU_FLAG "-mtune=native")
endif()
check_cxx_compiler_flag("-fstrict-flex-arrays=3" PDVZIP_HAS_STRICT_FLEX_ARRAYS)

target_compile_options(pdvzip PRIVATE
  -Wall
  -Wextra
  -Wpedantic
  -Wshadow
  -Wconversion
  -Wformat
  -Wformat-security
  "${PDVZIP_OPT_LEVEL}"
  "${PDVZIP_CPU_FLAG}"
  -pipe
  -fstack-protector-strong
  -fstack-clash-protection
  -fPIE
  -ftrivial-auto-var-init=zero
  -fvisibility=hidden
  -fvisibility-inlines-hidden
  -ffunction-sections
  -fdata-sections
)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|i[3-6]86)$")
  target_compile_options(pdvzip PRIVATE -fcf-protection=full)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  target_compile_options(pdvzip PRIVATE -mbranch-protection=standard)
endif()
if(PDVZIP_HAS_STRICT_FLEX_ARRAYS)
  target_compile_options(pdvzip PRIVATE -fstrict-flex-arrays=3)
endif()

# Keep conversion diagnostics enabled for pdvzip while avoiding warning noise
# from the trimmed lodepng implementation.
set_source_files_properties(lodepng/lodepng.cpp PROPERTIES
  COMPILE_OPTIONS -Wno-conversion
)

# When building at -O3, optimize cold CLI, script-rendering, and file-I/O
# translation units for size so hot inner loops keep -O3 without inflating the
# binary on once-per-run code.
if(PDVZIP_OPT_LEVEL STREQUAL "-O3")
  set_source_files_properties(
    main.cpp
    display_info.cpp
    program_args.cpp
    user_input.cpp
    script_builder.cpp
    script_text_builder.cpp
    binary_utils.cpp
    file_io.cpp
    polyglot_assembly.cpp
    PROPERTIES COMPILE_OPTIONS -Os
  )
endif()

target_compile_definitions(pdvzip PRIVATE
  NDEBUG
  _GLIBCXX_ASSERTIONS
)
if(NOT PDVZIP_OPT_LEVEL STREQUAL "-O0")
  target_compile_definitions(pdvzip PRIVATE "_FORTIFY_SOURCE=${PDVZIP_FORTIFY_LEVEL}")
endif()

target_link_options(pdvzip PRIVATE
  -s
  -pie
  -Wl,--gc-sections
  -Wl,-z,relro,-z,now,-z,noexecstack,-z,separate-code
)

target_include_directories(pdvzip PRIVATE "${LIBDEFLATE_INCLUDE_DIR}")
target_link_libraries(pdvzip PRIVATE "${LIBDEFLATE_LIBRARY}" ZLIB::ZLIB Threads::Threads)

if(PDVZIP_ENABLE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT PDVZIP_IPO_SUPPORTED OUTPUT PDVZIP_IPO_ERROR LANGUAGES CXX)
  if(NOT PDVZIP_IPO_SUPPORTED)
    message(FATAL_ERROR "The selected compiler does not support LTO: ${PDVZIP_IPO_ERROR}")
  endif()
  set_property(TARGET pdvzip PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

# ---------------------------------------------------------------------------
# Regression tests (opt-in):
#   cmake -S . -B build/tests -DPDVZIP_BUILD_TESTS=ON -DPDVZIP_ENABLE_LTO=OFF
#   cmake --build build/tests && ctest --test-dir build/tests --output-on-failure
# ---------------------------------------------------------------------------
option(PDVZIP_BUILD_TESTS "Build and register the regression tests with CTest" OFF)

if(PDVZIP_BUILD_TESTS)
  enable_testing()
  find_package(Python3 REQUIRED COMPONENTS Interpreter)

  # The program sources without main(), built once for every test suite.
  get_target_property(PDVZIP_SOURCES pdvzip SOURCES)
  list(REMOVE_ITEM PDVZIP_SOURCES main.cpp)
  add_library(pdvzip_test_core STATIC ${PDVZIP_SOURCES})
  target_include_directories(pdvzip_test_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_options(pdvzip_test_core PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -O1
    -g
  )
  target_compile_definitions(pdvzip_test_core PUBLIC
    _GLIBCXX_ASSERTIONS
  )
  target_include_directories(pdvzip_test_core PRIVATE "${LIBDEFLATE_INCLUDE_DIR}")
  target_link_libraries(pdvzip_test_core PUBLIC "${LIBDEFLATE_LIBRARY}" ZLIB::ZLIB Threads::Threads)

  # Tests that create files run in a scratch directory inside the build tree.
  set(PDVZIP_TEST_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/test-work")
  file(MAKE_DIRECTORY "${PDVZIP_TEST_WORK_DIR}")

  file(GLOB PDVZIP_TEST_SUITES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_tests.cpp")
  foreach(suite IN LISTS PDVZIP_TEST_SUITES)
    get_filename_component(name "${suite}" NAME_WE)
    add_executable(${name} "${suite}")
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -O1 -g)
    target_link_libraries(${name} PRIVATE pdvzip_test_core)
    if(name STREQUAL "output_descriptor_tests")
      target_link_options(${name} PRIVATE "-Wl,--wrap=open,--wrap=write,--wrap=fchmod,--wrap=fsync,--wrap=close,--wrap=linkat,--wrap=renameat2,--wrap=link")
    elseif(name STREQUAL "archive_path_resource_tests")
      target_compile_definitions(${name} PRIVATE PDVZIP_WRAP_ZLIB)
      target_link_options(${name} PRIVATE "-Wl,--wrap=inflate,--wrap=inflateInit2_")
    endif()
    add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY "${PDVZIP_TEST_WORK_DIR}")
  endforeach()

  add_executable(main_error_sanitization_test tests/main_error_sanitization.cpp binary_utils.cpp)
  target_include_directories(main_error_sanitization_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_options(main_error_sanitization_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -O1 -g)
  add_test(NAME main_error_sanitization_test COMMAND main_error_sanitization_test)

  # Optional independent reference codec. Only tests link libpng.
  find_package(PNG QUIET)
  if(PNG_FOUND)
    foreach(name IN ITEMS libpng_compare libpng_compare_native libpng_compare_scalar)
      add_executable(${name} tests/libpng_compare.cpp)
      target_link_libraries(${name} PRIVATE pdvzip_test_core PNG::PNG)
      target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -O1)
      add_test(NAME ${name} COMMAND ${name})
    endforeach()
    # Resolve the codec symbols from these objects before the static test library.
    target_sources(libpng_compare_native PRIVATE lodepng/lodepng.cpp)
    target_compile_options(libpng_compare_native PRIVATE "${PDVZIP_CPU_FLAG}")
    target_sources(libpng_compare_scalar PRIVATE lodepng/lodepng.cpp)
    target_compile_definitions(libpng_compare_scalar PRIVATE LODEPNG_FORCE_SCALAR)
  endif()

  foreach(script IN ITEMS linux_extraction_tests indexed_image_memory_test cover_archive_tests)
    add_test(NAME ${script}
      COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tests/${script}.py" $<TARGET_FILE:pdvzip>
      WORKING_DIRECTORY "${PDVZIP_TEST_WORK_DIR}")
  endforeach()

  add_test(NAME upcase_table_matches_generator
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_upcase_table.py"
      --check "${CMAKE_CURRENT_SOURCE_DIR}/archive_analysis.cpp")
endif()
