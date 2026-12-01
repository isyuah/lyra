include(FetchContent)

function(lyra_enable_idna runtime)
    FetchContent_Declare(lyra_ada_idna
        URL https://codeload.github.com/ada-url/idna/tar.gz/refs/tags/v0.9.0
        URL_HASH SHA256=7bce3c7216db478c379ce57c599540549c2ba602f9230e5d7f6b082e6083c943
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE SOURCE_SUBDIR lyra-no-subproject)
    FetchContent_MakeAvailable(lyra_ada_idna)
    add_library(lyraAdaIdna OBJECT "${lyra_ada_idna_SOURCE_DIR}/src/idna.cpp")
    target_include_directories(lyraAdaIdna SYSTEM PUBLIC "${lyra_ada_idna_SOURCE_DIR}/include")
    target_compile_features(lyraAdaIdna PRIVATE cxx_std_20)
    target_compile_options(lyraAdaIdna PRIVATE -fno-exceptions -fno-rtti)
    target_sources(${runtime} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/dns_name.cpp")
    target_link_libraries(${runtime} PRIVATE lyraAdaIdna)
    install(FILES "${lyra_ada_idna_SOURCE_DIR}/LICENSE-APACHE" "${lyra_ada_idna_SOURCE_DIR}/LICENSE-MIT"
        DESTINATION share/lyra/licenses/ada-idna)
endfunction()
