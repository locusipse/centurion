# The system's libcurl (ADR-0116 section 6): the one dependency outside the engine's set, and the only one found on the
# host. The `anthropic` vendor of `turn.call` speaks HTTPS through it; the host's libcurl brings the host's TLS library,
# its certificate store and its security updates. It must be 7.85.0 or later, the first with CURLOPT_PROTOCOLS_STR, and
# built with HTTPS. Anything else fails the configure with one line naming what to install.
#
# Only the module `centurion.host.https` includes curl's headers; `centurion_system::libcurl` is linked by the host library
# alone.

include_guard(GLOBAL)

set(CENTURION_LIBCURL_MINIMUM "7.85.0")
set(_centurion_libcurl_install
    "install the system's libcurl ${CENTURION_LIBCURL_MINIMUM} or later with HTTPS: libcurl4-openssl-dev (Debian, Ubuntu) or libcurl-devel (Fedora, RHEL); on macOS it comes with the SDK")

# The CMake module, never a CURLConfig.cmake an ambient curl build installed: the library is the host's.
set(CURL_NO_CURL_CMAKE ON)
find_package(CURL MODULE QUIET)
if(NOT CURL_FOUND)
  message(FATAL_ERROR "libcurl was not found: ${_centurion_libcurl_install}")
endif()
if(CURL_VERSION_STRING VERSION_LESS CENTURION_LIBCURL_MINIMUM)
  message(FATAL_ERROR "libcurl ${CURL_VERSION_STRING} is older than ${CENTURION_LIBCURL_MINIMUM}: ${_centurion_libcurl_install}")
endif()

# The library's own report, from a program run against it: its version, and whether it speaks HTTPS.
if(NOT DEFINED CACHE{CENTURION_LIBCURL_HTTPS} OR NOT CENTURION_LIBCURL_HTTPS_LIBRARY STREQUAL CURL_LIBRARIES)
  set(_probe "${CMAKE_BINARY_DIR}/libcurl-probe.c")
  file(WRITE "${_probe}" [=[
#include <curl/curl.h>
#include <stdio.h>
#include <string.h>
int main(void) {
  curl_version_info_data const* info = curl_version_info(CURLVERSION_NOW);
  int https = 0;
  for (char const* const* p = info->protocols; p && *p; ++p) {
    if (strcmp(*p, "https") == 0) {
      https = 1;
    }
  }
  printf("%s %d", info->version, https && (info->features & CURL_VERSION_SSL) != 0);
  return 0;
}
]=])
  try_run(_run _compiled SOURCES "${_probe}"
    CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${CURL_INCLUDE_DIRS}"
    LINK_LIBRARIES ${CURL_LIBRARIES}
    RUN_OUTPUT_VARIABLE _report)
  if(NOT _compiled OR NOT _run EQUAL 0)
    message(FATAL_ERROR "libcurl at ${CURL_LIBRARIES} could not be linked and run: ${_centurion_libcurl_install}")
  endif()
  string(REPLACE " " ";" _report "${_report}")
  list(GET _report 0 _version)
  list(GET _report 1 _https)
  if(_version VERSION_LESS CENTURION_LIBCURL_MINIMUM)
    message(FATAL_ERROR "libcurl ${_version} is older than ${CENTURION_LIBCURL_MINIMUM}: ${_centurion_libcurl_install}")
  endif()
  if(NOT _https)
    message(FATAL_ERROR "libcurl ${_version} was built without HTTPS: ${_centurion_libcurl_install}")
  endif()
  set(CENTURION_LIBCURL_HTTPS "${_version}" CACHE INTERNAL "The system libcurl's version, checked for HTTPS")
  set(CENTURION_LIBCURL_HTTPS_LIBRARY "${CURL_LIBRARIES}" CACHE INTERNAL "The library the HTTPS check ran against")
endif()
message(STATUS "libcurl: ${CENTURION_LIBCURL_HTTPS} (${CURL_LIBRARIES}), HTTPS")

# The library, and its headers only when they are not in a system include directory: FindCURL's `CURL::libcurl` names
# the SDK's or the distribution's `usr/include`, and an explicit `-isystem` there puts the C headers ahead of libc++'s.
add_library(centurion_system::libcurl INTERFACE IMPORTED GLOBAL)
target_link_libraries(centurion_system::libcurl INTERFACE ${CURL_LIBRARIES})
if(NOT CURL_INCLUDE_DIRS MATCHES "/usr/include/?$")
  target_include_directories(centurion_system::libcurl SYSTEM INTERFACE ${CURL_INCLUDE_DIRS})
endif()
