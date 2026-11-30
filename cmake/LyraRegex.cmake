include(FetchContent)

function(lyra_enable_regex runtime)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(RE2_BUILD_TESTING OFF)
    set(BUILD_SHARED_LIBS OFF)
    FetchContent_Declare(lyra_re2
        URL https://codeload.github.com/google/re2/tar.gz/refs/tags/2023-03-01
        URL_HASH SHA256=7a9a4824958586980926a300b4717202485c4b4115ac031822e29aa4ef207e48
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(lyra_re2)
    set_target_properties(re2 PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib" PUBLIC_HEADER "")
    target_sources(${runtime} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/regex.cpp")
    target_link_libraries(${runtime} PRIVATE re2)
    install(TARGETS re2 ARCHIVE DESTINATION lib)
    install(FILES "${lyra_re2_SOURCE_DIR}/LICENSE" DESTINATION share/lyra/licenses/re2)
endfunction()
