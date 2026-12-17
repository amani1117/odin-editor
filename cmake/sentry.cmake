# Crash reports to Sentry (docs/crash-reporting.md): optional, opt-in at run time, and only compiled
# in when the build is given a DSN. Without one (the default, every open-source build) the Sentry
# SDK is not downloaded, not linked, and src/core/crash_upload.cpp is a stub that sends nothing.
#
# Where the DSN comes from, first found wins:
#   cmake -DODIN_SENTRY_DSN=https://<key>@o<org>.ingest.sentry.io/<project>
#   the environment variable ODIN_SENTRY_DSN at configure time
#   cmake/sentry.local.cmake (gitignored): set(ODIN_SENTRY_DSN "https://...")
# The DSN is never printed by the configure step.
#
# The SDK: sentry-native (MIT), the release archive (submodules included) pinned by its hash.
# Backend (ODIN_SENTRY_BACKEND): inproc by default everywhere (see below); crashpad (an out-of-process
# handler: crashpad_handler ships next to odin-editor) or breakpad on request.
#
# Defines `odin_sentry` (an interface target) and ODIN_SENTRY_ENABLED.

set(ODIN_SENTRY_DSN "" CACHE STRING "Sentry DSN compiled into the editor (empty: no Sentry at all)")
set(ODIN_SENTRY_BACKEND "" CACHE STRING "sentry-native backend: crashpad, breakpad, inproc (empty: the platform's default)")

set(_odin_dsn "${ODIN_SENTRY_DSN}")
if(NOT _odin_dsn AND DEFINED ENV{ODIN_SENTRY_DSN})
	set(_odin_dsn "$ENV{ODIN_SENTRY_DSN}")
endif()
if(NOT _odin_dsn AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/sentry.local.cmake")
	include("${CMAKE_CURRENT_LIST_DIR}/sentry.local.cmake")
	set(_odin_dsn "${ODIN_SENTRY_DSN}")
endif()

add_library(odin_sentry INTERFACE)
set(ODIN_SENTRY_ENABLED OFF)
if(NOT _odin_dsn)
	message(STATUS "Sentry: off (no ODIN_SENTRY_DSN; crash reports stay local)")
	return()
endif()

# inproc by default on every platform: its crash event goes through before_send / on_crash (scrubbed)
# and carries no memory. crashpad and breakpad upload a minidump, which holds thread stacks (they may
# hold fragments of prompts or files) and the process environment (home paths, variables): opt in
# with -DODIN_SENTRY_BACKEND=crashpad (macOS / Windows MSVC) or breakpad (Linux) knowingly.
set(_odin_backend "${ODIN_SENTRY_BACKEND}")
if(NOT _odin_backend)
	set(_odin_backend inproc)
endif()
if(_odin_backend STREQUAL "crashpad" AND MINGW)
	message(WARNING "Sentry: crashpad does not cross-build with MinGW here; using inproc")
	set(_odin_backend inproc)
endif()
message(STATUS "Sentry: on (sentry-native 0.17.7, ${_odin_backend} backend; nothing is sent without the user's consent)")

include(FetchContent)
FetchContent_Declare(sentry
	URL https://github.com/getsentry/sentry-native/releases/download/0.17.7/sentry-native.zip
	URL_HASH SHA256=abd241373670bcdc35d8ecf8e557dd1555eb38e1e65e3925fdbe36265b9438bf
	DOWNLOAD_EXTRACT_TIMESTAMP ON
	EXCLUDE_FROM_ALL)
set(SENTRY_BACKEND "${_odin_backend}" CACHE STRING "" FORCE)
set(SENTRY_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(SENTRY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SENTRY_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SENTRY_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(SENTRY_BUILD_RUNTIMESTATIC ON CACHE BOOL "" FORCE)
set(SENTRY_INTEGRATION_QT OFF CACHE BOOL "" FORCE)
set(CRASHPAD_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
# libgit2 (included before) declares option(CMAKE_C_EXTENSIONS OFF), a cache entry that reaches every
# later project: sentry would build in strict ISO C (-std=c11), where glibc hides siginfo_t, ucontext_t
# and CLOCK_MONOTONIC (sentry.h, sentry_utils.h). Its sources expect the GNU dialect (gnu11): a normal
# variable shadows the cache entry for sentry's targets alone (crashpad / breakpad / libunwind included).
set(CMAKE_C_EXTENSIONS ON)
FetchContent_MakeAvailable(sentry)
unset(CMAKE_C_EXTENSIONS)

target_link_libraries(odin_sentry INTERFACE sentry::sentry)
if(MINGW)
	# WaitOnAddress / WakeByAddressSingle (sentry's batcher): MSVC finds them through a #pragma
	target_link_libraries(odin_sentry INTERFACE synchronization)
endif()
target_compile_definitions(odin_sentry INTERFACE ODIN_WITH_SENTRY=1)
# the DSN reaches src/core/crash_upload.cpp alone (a source property set in the top CMakeLists.txt)
set(ODIN_SENTRY_SOURCE_DEFINITIONS "ODIN_SENTRY_DSN=\"${_odin_dsn}\"" "ODIN_SENTRY_BACKEND_NAME=\"${_odin_backend}\"")
if(_odin_backend STREQUAL "crashpad")
	list(APPEND ODIN_SENTRY_SOURCE_DEFINITIONS ODIN_SENTRY_CRASHPAD=1)
endif()
set(ODIN_SENTRY_ENABLED ON)
set(ODIN_SENTRY_BACKEND_RESOLVED "${_odin_backend}")
