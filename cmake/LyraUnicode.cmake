include(FetchContent)

function(lyra_enable_unicode runtime)
    FetchContent_Declare(lyra_utf8proc
        URL https://codeload.github.com/JuliaStrings/utf8proc/tar.gz/refs/tags/v2.12.0
        URL_HASH SHA256=f564011d38b2888d583d510b08e69ffa15aa117155db1b9b49ef1dfe1fa25111
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE SOURCE_SUBDIR lyra-no-subproject)
    FetchContent_MakeAvailable(lyra_utf8proc)
    add_library(lyraUtf8proc OBJECT "${lyra_utf8proc_SOURCE_DIR}/utf8proc.c")
    target_compile_definitions(lyraUtf8proc PUBLIC UTF8PROC_STATIC)
    target_include_directories(lyraUtf8proc SYSTEM PUBLIC "${lyra_utf8proc_SOURCE_DIR}")
    target_sources(${runtime} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/unicode.cpp")
    target_link_libraries(${runtime} PRIVATE lyraUtf8proc)
    install(FILES "${lyra_utf8proc_SOURCE_DIR}/LICENSE.md" DESTINATION share/lyra/licenses/utf8proc)
endfunction()
