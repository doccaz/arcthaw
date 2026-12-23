cmake_minimum_required(VERSION 3.16)
project(arcthaw VERSION 0.1.0
        DESCRIPTION "Native Linux extractor for a family of FreeArc-based archives" LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra)

# awc stage: the vendored balrogg Opus decoder (GPL-3.0, C) plus our container code. The C library has generic global
# names (crc32c, xmalloc, opus_decode, ...), so it is linked as ONE relocatable object in which only its two entry points
# stay global.
set(BALROGG ${CMAKE_SOURCE_DIR}/third_party/balrogg)
set(BALROGG_C
  sys/common.c sys/map.c sys/file.c sys/cpu.c sys/crc.c
  coder/rc.c coder/model.c coder/cm.c coder/cmmix.c coder/acm.c
  fmt/arc.c fmt/cmt.c fmt/ogg.c
  opus/opus.c opus/acm.c)
file(GLOB BALROGG_PARSE_C ${BALROGG}/src/opus/parse/*.c)
list(TRANSFORM BALROGG_C PREPEND ${BALROGG}/src/)
add_library(balrogg_obj OBJECT ${BALROGG_C} ${BALROGG_PARSE_C})
target_compile_options(balrogg_obj PRIVATE -std=gnu99 -O2 -w)
target_compile_definitions(balrogg_obj PRIVATE HAVE_CONFIG_H)
target_include_directories(balrogg_obj PRIVATE ${BALROGG} ${BALROGG}/src)
set(BALROGG_O ${CMAKE_BINARY_DIR}/balrogg_opus.o)
add_custom_command(OUTPUT ${BALROGG_O}
  COMMAND ld -r -o ${BALROGG_O}.tmp $<TARGET_OBJECTS:balrogg_obj>
  COMMAND objcopy --keep-global-symbol=opus_unpack_mem --keep-global-symbol=opus_unpack_free ${BALROGG_O}.tmp ${BALROGG_O}
  COMMAND ${CMAKE_COMMAND} -E remove ${BALROGG_O}.tmp
  DEPENDS balrogg_obj
  COMMAND_EXPAND_LISTS)
set_source_files_properties(${BALROGG_O} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
set(AWC_SRC src/codecs/awc.cpp src/codecs/awc_crc32c.cpp src/codecs/awc_layout.cpp src/codecs/awc_opus.cpp src/codecs/awc_store.cpp ${BALROGG_O})

add_executable(arcthaw src/main.cpp src/magic2_stream.cpp src/freearc.cpp src/lzma_raw.cpp src/process.cpp src/pipeline.cpp src/codecs/delta.cpp src/codecs/dispack.cpp src/codecs/srep.cpp src/codecs/xtool.cpp src/codecs/rpf.cpp src/codecs/ttpf.cpp src/codecs/magic2.cpp src/codecs/magic2_core.cpp src/codecs/magic2_cost.cpp src/codecs/xtool_bink.cpp src/codecs/bink.cpp ${AWC_SRC})
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_library(DEFLATE_LIB deflate REQUIRED)
find_library(ZSTD_LIB zstd REQUIRED)
find_path(ZSTD_INC zstd.h REQUIRED)
find_path(DEFLATE_INC libdeflate.h REQUIRED)

# Vendored third-party library (Apache-2.0); built unmodified, with a portable replacement for its precompiled header.
file(GLOB PREFLATE_SRC third_party/preflate/*.cpp third_party/preflate/support/*.cpp)
add_library(preflate STATIC ${PREFLATE_SRC})
target_include_directories(preflate SYSTEM PUBLIC third_party/preflate third_party/preflate/support)
target_compile_options(preflate PUBLIC -include ${CMAKE_SOURCE_DIR}/third_party/preflate/pch.h)
target_compile_options(preflate PRIVATE -w)
target_link_libraries(preflate Threads::Threads)

target_compile_definitions(arcthaw PRIVATE ARCTHAW_VERSION="${PROJECT_VERSION}")
target_link_libraries(arcthaw Threads::Threads preflate ZLIB::ZLIB ${DEFLATE_LIB} ${ZSTD_LIB})
target_include_directories(arcthaw PRIVATE ${DEFLATE_INC} ${ZSTD_INC})
add_executable(delta_test tests/delta_test.cpp src/codecs/delta.cpp)
add_executable(dispack_test tests/dispack_test.cpp src/codecs/dispack.cpp)
add_executable(srep_test tests/srep_test.cpp src/codecs/srep.cpp)
add_executable(xtool_test tests/xtool_test.cpp src/codecs/xtool.cpp)
target_link_libraries(xtool_test preflate ZLIB::ZLIB)
add_executable(rpf_test tests/rpf_test.cpp src/codecs/rpf.cpp)
target_link_libraries(rpf_test preflate ZLIB::ZLIB ${DEFLATE_LIB} Threads::Threads)
target_include_directories(rpf_test PRIVATE ${DEFLATE_INC})
add_executable(ttpf_test tests/ttpf_test.cpp src/codecs/ttpf.cpp)
target_link_libraries(ttpf_test ZLIB::ZLIB ${DEFLATE_LIB} Threads::Threads)
target_include_directories(ttpf_test PRIVATE ${DEFLATE_INC})
add_executable(awc_test tests/awc_test.cpp src/lzma_raw.cpp ${AWC_SRC})
target_link_libraries(awc_test Threads::Threads)
add_executable(magic2_test tests/magic2_test.cpp src/codecs/magic2.cpp src/codecs/magic2_core.cpp src/codecs/magic2_cost.cpp)
target_link_libraries(magic2_test Threads::Threads)
add_executable(xtool_bink_test tests/xtool_bink_test.cpp src/codecs/xtool_bink.cpp)
target_link_libraries(xtool_bink_test ${ZSTD_LIB} Threads::Threads)
target_include_directories(xtool_bink_test PRIVATE ${ZSTD_INC})
add_executable(bink_test tests/bink_test.cpp src/codecs/bink.cpp)
target_link_libraries(bink_test Threads::Threads)

# ---- tests --------------------------------------------------------------------------------------------------------------
# `ctest --test-dir build` runs every suite whose vectors exist. The vectors are generated, not stored in the repository (see
# docs/specs and scripts/gen_*_vectors.py); ARCTHAW_VECTORS names the directory that holds vec-*/ (default: work/).
# Labels: `fast` (seconds to a couple of minutes) and `slow` (several minutes: the largest real streams), e.g. ctest -L fast
enable_testing()
set(ARCTHAW_VECTORS "${CMAKE_SOURCE_DIR}/work" CACHE PATH "Directory holding the generated test vectors (vec-*/cases)")
function(arcthaw_test name exe subdir label)   # further arguments follow the cases directory on the command line
  if(IS_DIRECTORY "${ARCTHAW_VECTORS}/${subdir}")
    add_test(NAME ${name} COMMAND ${exe} "${ARCTHAW_VECTORS}/${subdir}" ${ARGN})
    set_tests_properties(${name} PROPERTIES LABELS ${label} TIMEOUT 3600)
  else()
    message(STATUS "test ${name}: no vectors in ${ARCTHAW_VECTORS}/${subdir}, not registered")
  endif()
endfunction()
arcthaw_test(delta delta_test vec-delta/cases fast)
arcthaw_test(dispack dispack_test vec-dispack/cases fast)
arcthaw_test(srep srep_test vec-srep/cases fast)
arcthaw_test(xtool xtool_test vec-xtool/cases fast)
arcthaw_test(rpf rpf_test vec-rpf/cases fast)
arcthaw_test(ttpf ttpf_test vec-ttpf/cases fast)
arcthaw_test(awc awc_test vec-awc/cases fast)
arcthaw_test(xtool_bink xtool_bink_test vec-xtool-bink/cases fast "${ARCTHAW_VECTORS}/vec-xtool-bink/bink_stub.tsv")
arcthaw_test(bink_real bink_test vec-bink/cases fast s0)
arcthaw_test(bink_errors bink_test vec-bink/cases fast err-)
arcthaw_test(bink_robust bink_test vec-bink/cases fast robust-)
arcthaw_test(bink_multitrack bink_test vec-bink/cases slow m0)
arcthaw_test(magic2 magic2_test vec-magic2/cases slow)
