# Newer Tracy archives no longer contain Zstd, all versions share this one.
set(_tracy_zstd_dir "${tracy_69_SOURCE_DIR}/zstd")
set(_tracy_zstd_sources
    decompress/zstd_ddict.c
    decompress/zstd_decompress_block.c
    decompress/huf_decompress.c
    decompress/zstd_decompress.c
    common/zstd_common.c
    common/error_private.c
    common/xxhash.c
    common/entropy_common.c
    common/debug.c
    common/threading.c
    common/pool.c
    common/fse_decompress.c
    compress/zstd_ldm.c
    compress/zstd_compress_superblock.c
    compress/zstd_opt.c
    compress/zstd_compress_sequences.c
    compress/fse_compress.c
    compress/zstd_double_fast.c
    compress/zstd_compress.c
    compress/zstd_compress_literals.c
    compress/hist.c
    compress/zstdmt_compress.c
    compress/zstd_lazy.c
    compress/huf_compress.c
    compress/zstd_fast.c
    dictBuilder/zdict.c
    dictBuilder/cover.c
    dictBuilder/divsufsort.c
    dictBuilder/fastcover.c
)
list(TRANSFORM _tracy_zstd_sources PREPEND "${_tracy_zstd_dir}/")

add_library(mcdev-tracy-zstd STATIC ${_tracy_zstd_sources})
target_include_directories(mcdev-tracy-zstd PUBLIC "${_tracy_zstd_dir}")
target_compile_definitions(mcdev-tracy-zstd PRIVATE ZSTD_DISABLE_ASM)
if(MSVC)
    target_compile_options(mcdev-tracy-zstd PRIVATE /W0)
else()
    target_compile_options(mcdev-tracy-zstd PRIVATE -w)
endif()

# One version of the server and the code that captures with it. All versions end up in one library, so each gets a
# namespace of its own: `tracy` is a macro for tracy_<protocol>.
foreach(_protocol IN LISTS _mcdev_tracy_protocols)
    set(_common "${tracy_${_protocol}_SOURCE_DIR}/public/common")
    set(_server "${tracy_${_protocol}_SOURCE_DIR}/server")

    add_library(mcdev-tracy-server-${_protocol} STATIC
        "${_common}/tracy_lz4.cpp"
        "${_common}/tracy_lz4hc.cpp"
        "${_common}/TracySocket.cpp"
        "${_common}/TracyStackFrames.cpp"
        "${_common}/TracySystem.cpp"
        "${_server}/TracyMemory.cpp"
        "${_server}/TracyMmap.cpp"
        "${_server}/TracyPrint.cpp"
        "${_server}/TracySysUtil.cpp"
        "${_server}/TracyTaskDispatch.cpp"
        "${_server}/TracyTextureCompression.cpp"
        "${_server}/TracyThreadCompress.cpp"
        src/worker.cpp
    )
    if(EXISTS "${_server}/TracyLocks.cpp") # since 0.15
        target_sources(mcdev-tracy-server-${_protocol} PRIVATE "${_server}/TracyLocks.cpp")
    endif()
    target_compile_features(mcdev-tracy-server-${_protocol} PUBLIC cxx_std_20)
    target_compile_definitions(mcdev-tracy-server-${_protocol} PUBLIC
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        NO_PARALLEL_SORT
        tracy=tracy_${_protocol}
        ___tracy_set_thread_name=tracy_${_protocol}_set_thread_name
        # Tracy 0.12 and later use the names of Capstone 6.
        CS_ARCH_AARCH64=CS_ARCH_ARM64
        AARCH64_OP_IMM=ARM64_OP_IMM
        aarch64=arm64
    )
    target_include_directories(mcdev-tracy-server-${_protocol} PUBLIC
        "${_common}"
        "${_server}"
        compat
        "${capstone_SOURCE_DIR}/include/capstone"
    )
    target_link_libraries(mcdev-tracy-server-${_protocol} PUBLIC mcdev-tracy-zstd capstone)
    if(WIN32)
        target_link_libraries(mcdev-tracy-server-${_protocol} PUBLIC ws2_32 dbghelp)
    else()
        find_package(Threads REQUIRED)
        target_link_libraries(mcdev-tracy-server-${_protocol} PUBLIC Threads::Threads)
    endif()

    add_library(mcdev-tracy-capture-${_protocol} STATIC src/capture.cpp src/result_builder.cpp)
    target_link_libraries(mcdev-tracy-capture-${_protocol} PRIVATE mcdev-tracy-server-${_protocol})

    if(MSVC)
        # With __forceinline the optimizer needs many minutes for TracyWorker.cpp of 0.15, with its own choice seconds.
        target_compile_definitions(mcdev-tracy-server-${_protocol} PUBLIC
            __TRACYFORCEINLINE_HPP__
            tracy_force_inline=inline
            "tracy_no_inline=__declspec(noinline)"
        )
        target_compile_options(mcdev-tracy-server-${_protocol} PRIVATE /W0 /utf-8)
        target_compile_options(mcdev-tracy-capture-${_protocol} PRIVATE /W4 /permissive- /EHsc /utf-8)
    else()
        target_compile_options(mcdev-tracy-server-${_protocol} PRIVATE -w)
    endif()
endforeach()
