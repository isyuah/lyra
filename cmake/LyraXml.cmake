include(FetchContent)

function(lyra_add_xml runtime)
    set(EXPAT_SHARED_LIBS OFF)
    set(EXPAT_BUILD_TOOLS OFF)
    set(EXPAT_BUILD_EXAMPLES OFF)
    set(EXPAT_BUILD_TESTS OFF)
    set(EXPAT_BUILD_DOCS OFF)
    set(EXPAT_BUILD_PKGCONFIG OFF)
    set(EXPAT_ENABLE_INSTALL OFF)
    FetchContent_Declare(lyra_expat
        URL
            https://github.com/libexpat/libexpat/releases/download/R_2_11_0/expat-2.11.0.tar.gz
            https://downloads.sourceforge.net/project/expat/expat/2.11.0/expat-2.11.0.tar.gz
        URL_HASH SHA256=b3e3fcbb629e4d357a9cc0af5b146b85959bcf1cefe87e529d2c0a9234be737f
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(lyra_expat)
    set_target_properties(expat PROPERTIES OUTPUT_NAME expat DEBUG_POSTFIX "" ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
    add_library(lyraXml STATIC "${runtime}/xml.cpp")
    target_compile_options(lyraXml PRIVATE -fno-exceptions -fno-rtti)
    target_link_libraries(lyraXml PRIVATE expat)
    set_target_properties(lyraXml PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
    install(TARGETS lyraXml expat ARCHIVE DESTINATION lib)
    install(FILES "${lyra_expat_SOURCE_DIR}/COPYING" DESTINATION share/lyra/licenses/expat)
endfunction()
