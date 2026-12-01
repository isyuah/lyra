include(FetchContent)

function(lyra_enable_zstd compression)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(ZSTD_BUILD_STATIC ON)
    set(ZSTD_BUILD_SHARED OFF)
    set(ZSTD_BUILD_TESTS OFF)
    set(ZSTD_BUILD_PROGRAMS OFF)
    set(ZSTD_BUILD_CONTRIB OFF)
    set(ZSTD_BUILD_DICTBUILDER OFF)
    set(ZSTD_LEGACY_SUPPORT OFF)
    set(ZSTD_MULTITHREAD_SUPPORT OFF)
    FetchContent_Declare(lyra_zstd
        URL https://codeload.github.com/facebook/zstd/tar.gz/refs/tags/v1.5.7
        URL_HASH SHA256=37d7284556b20954e56e1ca85b80226768902e2edabd3b649e9e72c0c9012ee3
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE SOURCE_SUBDIR build/cmake EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(lyra_zstd)
    set_target_properties(libzstd_static PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib" OUTPUT_NAME zstd)
    target_link_libraries(${compression} PRIVATE libzstd_static)
    install(TARGETS libzstd_static ARCHIVE DESTINATION lib)
    install(FILES "${lyra_zstd_SOURCE_DIR}/LICENSE" DESTINATION share/lyra/licenses/zstd)
endfunction()
