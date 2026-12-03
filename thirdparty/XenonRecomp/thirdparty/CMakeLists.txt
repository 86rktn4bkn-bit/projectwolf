# projectwolf: trimmed third-party setup for the vendored XenonRecomp tools
add_subdirectory(${THIRDPARTY_ROOT}/disasm)

if (NOT TARGET fmt::fmt)
    add_library(fmt STATIC ${THIRDPARTY_ROOT}/fmt/src/format.cc ${THIRDPARTY_ROOT}/fmt/src/os.cc)
    target_include_directories(fmt PUBLIC ${THIRDPARTY_ROOT}/fmt/include)
    add_library(fmt::fmt ALIAS fmt)
endif()

if (NOT TARGET tomlplusplus::tomlplusplus)
    add_library(tomlplusplus INTERFACE)
    target_include_directories(tomlplusplus INTERFACE ${THIRDPARTY_ROOT}/tomlplusplus/include)
    add_library(tomlplusplus::tomlplusplus ALIAS tomlplusplus)
endif()

if (NOT TARGET xxHash::xxhash)
    add_library(xxhash STATIC ${THIRDPARTY_ROOT}/xxHash/xxhash.c)
    target_include_directories(xxhash PUBLIC ${THIRDPARTY_ROOT}/xxHash)
    add_library(xxHash::xxhash ALIAS xxhash)
endif()
