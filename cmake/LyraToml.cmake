include(FetchContent)

function(lyra_prepare_tomlc17 source output)
    # Keep the upstream checkout reusable across SDK builds. The pinned parser
    # stores microseconds and stops scanning at the sixth fractional digit.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}/tomlc17.c" "${source}/tomlc17.h")
    file(READ "${source}/tomlc17.c" parser)
    file(READ "${source}/tomlc17.h" header)
    string(REPLACE "\r\n" "\n" parser "${parser}")

    string(REPLACE [=[  int micro_factor = 100000;
  while (isdigit(*p) && micro_factor) {
    *usec += (*p - '0') * micro_factor;
    micro_factor /= 10;
    p++;
  }]=] [=[  if (*p < '0' || *p > '9') {
    return 0;
  }
  int nano_factor = 100000000;
  while (*p >= '0' && *p <= '9') {
    *usec += (*p - '0') * nano_factor;
    nano_factor /= 10;
    p++;
  }]=] parser "${parser}")

    # The caller guarantees a NUL sentinel. Scan all fractional digits, even
    # when the literal is longer than the upstream temporary buffers.
    string(REPLACE [=[  char buffer[20];
  int len = sp->endp - sp->cur;
  if (len >= (int)sizeof(buffer)) {
    len = sizeof(buffer) - 1;
  }
  memcpy(buffer, sp->cur, len);
  buffer[len] = 0; // NUL

  char *p = buffer;]=] "  const char *p = sp->cur;\n  int len;" parser "${parser}")
    string(REPLACE [=[  // make a copy of sp->cur into buffer to ensure NUL terminated string
  char buffer[80];
  int len = sp->endp - sp->cur;
  if (len >= (int)sizeof(buffer)) {
    len = sizeof(buffer) - 1;
  }
  memcpy(buffer, sp->cur, len);
  buffer[len] = 0; // NUL
]=] "" parser "${parser}")
    string(REPLACE "  const char *p = buffer;\n  if (isdigit(p[0])" "  const char *p = sp->cur;\n  if (isdigit(p[0])" parser "${parser}")
    string(REPLACE "n = read_time(buffer," "n = read_time(p," parser "${parser}")
    string(REPLACE "  n = p - buffer;" "  n = p - sp->cur;" parser "${parser}")
    string(REPLACE [=[  for (; isdigit(*p); p++) {
    val = val * 10 + (*p - '0');
    if (val < 0) {
      return 0; // overflowed
    }
  }]=] [=[  for (; *p >= '0' && *p <= '9'; p++) {
    if (val > (INT_MAX - (*p - '0')) / 10) {
      return 0;
    }
    val = val * 10 + (*p - '0');
  }]=] parser "${parser}")

    # Keep RFC 3339's unknown local offset distinct from +00:00.
    string(REPLACE "tzminute <= 60" "tzminute < 60" parser "${parser}")
    string(REPLACE "  goto done; // datetimetz" "  if (tz == 0 && tzsign == '-') tz = TOML_UNKNOWN_OFFSET;\n  goto done; // datetimetz" parser "${parser}")
    string(REPLACE "&& !is_valid_timezone(tz)" "&& tz != TOML_UNKNOWN_OFFSET && !is_valid_timezone(tz)" parser "${parser}")
    string(REPLACE "usec" "nsec" parser "${parser}")
    string(REPLACE "usec" "nsec" header "${header}")
    string(REPLACE "typedef enum toml_type_t toml_type_t;" "typedef enum toml_type_t toml_type_t;\n#define TOML_UNKNOWN_OFFSET INT16_MIN" header "${header}")

    file(CONFIGURE OUTPUT "${output}/tomlc17.c" CONTENT "${parser}" @ONLY NEWLINE_STYLE UNIX)
    file(CONFIGURE OUTPUT "${output}/tomlc17.h" CONTENT "${header}" @ONLY NEWLINE_STYLE UNIX)
endfunction()

function(lyra_enable_toml runtime)
    FetchContent_Declare(lyra_tomlc17
        URL https://codeload.github.com/cktan/tomlc17/tar.gz/f6c98d0f69993a18e75cb8cc6cad672f0942c107
        URL_HASH SHA256=2619b380bf735c7eb327ad3b988e9785f6fe9ac6a53d7b7543caeda87e71e2a6
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
    FetchContent_MakeAvailable(lyra_tomlc17)
    set(generated "${CMAKE_CURRENT_BINARY_DIR}/tomlc17")
    lyra_prepare_tomlc17("${lyra_tomlc17_SOURCE_DIR}/src" "${generated}")
    target_sources(${runtime} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/toml.cpp" "${generated}/tomlc17.c")
    target_include_directories(${runtime} PRIVATE "${generated}")
    target_compile_features(${runtime} PRIVATE c_std_17)
    install(FILES "${lyra_tomlc17_SOURCE_DIR}/LICENSE" DESTINATION share/lyra/licenses/tomlc17)
endfunction()
