function(lyra_generate_time_zones source output)
    file(GLOB_RECURSE paths LIST_DIRECTORIES FALSE RELATIVE "${source}" "${source}/*")
    list(SORT paths)
    set(arrays "")
    set(entries "")
    set(next 0)
    foreach(path IN LISTS paths)
        file(READ "${source}/${path}" magic LIMIT 4 HEX)
        if(NOT magic STREQUAL "545a6966")
            continue()
        endif()
        file(SHA256 "${source}/${path}" digest)
        if(NOT DEFINED tz_${digest})
            set(tz_${digest} "zone_${next}")
            math(EXPR next "${next} + 1")
            file(READ "${source}/${path}" contents HEX)
            string(REGEX REPLACE "([0-9a-f][0-9a-f])" "\\\\x\\1" literals "${contents}")
            string(APPEND arrays "constexpr char ${tz_${digest}}[] = \"${literals}\";\n")
        endif()
        set(symbol "${tz_${digest}}")
        string(APPEND entries "    {\"${path}\", {${symbol}, sizeof(${symbol}) - 1}},\n")
    endforeach()
    file(CONFIGURE OUTPUT "${output}" CONTENT [=[
#include <algorithm>
#include <iterator>
#include <string_view>

const void* lyraTimeZoneLoadBundled(const void*, std::string_view (*)(std::string_view));

namespace {
@arrays@
struct Zone { std::string_view name, bytes; };
constexpr Zone zones[] = {
@entries@};

std::string_view findZone(std::string_view name) {
    auto found = std::lower_bound(std::begin(zones), std::end(zones), name,
        [](const Zone& zone, std::string_view key) { return zone.name < key; });
    return found != std::end(zones) && found->name == name ? found->bytes : std::string_view{};
}
}

extern "C" const void* lyraTimeZoneLoad(const void* name) {
    return lyraTimeZoneLoadBundled(name, findZone);
}
]=] @ONLY NEWLINE_STYLE UNIX)
endfunction()

function(lyra_add_windows_time_zones runtime)
    # IANA 2026f, compiled to TZif by the official Python tzdata distribution.
    set(version 2026.6)
    set(hash 0a10eec6e13ef16b627fabed9a5f2ba61a62b1c67f327305f4e7e412a70b4aec)
    set(url "https://files.pythonhosted.org/packages/0a/66/9a06c2227fedfd4919f0eaaa8b94377d9730882a7e4f95823c9a331ab5e1/tzdata-${version}-py2.py3-none-any.whl")
    set(cache "${CMAKE_BINARY_DIR}/../cache/lyra/toolchain")
    file(MAKE_DIRECTORY "${cache}")
    file(LOCK "${cache}/tzdata-${version}.lock" GUARD FUNCTION TIMEOUT 120)
    set(archive "${cache}/tzdata-${version}.whl")
    if(NOT EXISTS "${archive}")
        if(FETCHCONTENT_FULLY_DISCONNECTED)
            message(FATAL_ERROR "tzdata ${version} is not cached. Prefill ${archive} with the verified wheel.")
        endif()
        file(DOWNLOAD "${url}" "${archive}.part" EXPECTED_HASH "SHA256=${hash}" TLS_VERIFY ON TIMEOUT 90)
        file(RENAME "${archive}.part" "${archive}")
    endif()
    file(SHA256 "${archive}" digest)
    if(NOT digest STREQUAL hash)
        message(FATAL_ERROR "Unexpected checksum for ${archive}; expected ${hash}.")
    endif()
    set(data "${CMAKE_CURRENT_BINARY_DIR}/tzdata-${version}")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${data}")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/lyraWindowsTimeZones.cpp")
    lyra_generate_time_zones("${data}/tzdata/zoneinfo" "${output}")
    target_sources(${runtime} PRIVATE "${output}")
    set(licenses "${data}/tzdata-${version}.dist-info/licenses")
    install(FILES "${licenses}/LICENSE" "${licenses}/licenses/LICENSE_APACHE" DESTINATION share/lyra/licenses/tzdata)
endfunction()
