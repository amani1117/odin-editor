cmake_minimum_required(VERSION 3.21)
project(odin LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Windows: the C/C++ runtime linked into the executable (no Visual C++
# Redistributable to install); set before any target, Raven and libvterm included.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# EDITOR_SERVER_ONLY: the remote server alone (scripts/package_remote_server.sh cross-builds it for
# Linux hosts): no Raven, no libvterm, no libgit2, no editor
option(EDITOR_SERVER_ONLY "Build only odin-server (the remote development server)" OFF)
if(NOT EDITOR_SERVER_ONLY)
# Raven as a subproject: the library only, none of its programs.
set(RAVEN_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(RAVEN_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RAVEN_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(RAVEN_BUILD_WEB OFF CACHE BOOL "" FORCE)
# Small additions to Raven the editor needs (git blame column...), kept as patches
# over the pinned submodule and applied once at configure time.
find_package(Git QUIET)
file(GLOB RAVEN_PATCHES "${CMAKE_CURRENT_SOURCE_DIR}/patches/raven/*.patch")
list(SORT RAVEN_PATCHES)
foreach(patch IN LISTS RAVEN_PATCHES)
	if(NOT GIT_FOUND)
		message(FATAL_ERROR "git is needed to apply ${patch} to third_party/raven")
	endif()
	# a patch that applies is not there yet (asking the reverse question fails
	# once a later patch touched the same lines)
	execute_process(COMMAND "${GIT_EXECUTABLE}" apply --check "${patch}"
		WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/raven"
		RESULT_VARIABLE patch_missing OUTPUT_QUIET ERROR_QUIET)
	if(patch_missing EQUAL 0)
		execute_process(COMMAND "${GIT_EXECUTABLE}" apply "${patch}"
			WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/raven"
			RESULT_VARIABLE patch_result ERROR_VARIABLE patch_error)
		if(NOT patch_result EQUAL 0)
			message(FATAL_ERROR "cannot apply ${patch} to third_party/raven: ${patch_error}")
		endif()
		message(STATUS "Raven: applied ${patch}")
	endif()
endforeach()
add_subdirectory(third_party/raven EXCLUDE_FROM_ALL)
add_subdirectory(third_party/libvterm EXCLUDE_FROM_ALL)
# the repositories' status in process (src/git/status_engine)
include(cmake/libgit2.cmake)
endif()

file(GLOB_RECURSE EDITOR_SOURCES CONFIGURE_DEPENDS
	${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
# the slim remote server's own main (odin-server, below)
list(FILTER EDITOR_SOURCES EXCLUDE REGEX "src/remote/(server_main|headless)\\.cpp$")

# The version the remote server folder is named after (~/.odin-server/<version>/) and the
# handshake compares (docs/remote.md, "Versions")
find_package(Git QUIET)
set(EDITOR_VERSION "dev")
if(GIT_FOUND)
	execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --always --dirty
		WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" OUTPUT_VARIABLE EDITOR_GIT_VERSION
		OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE EDITOR_GIT_RESULT)
	if(EDITOR_GIT_RESULT EQUAL 0 AND EDITOR_GIT_VERSION)
		set(EDITOR_VERSION "${EDITOR_GIT_VERSION}")
	endif()
endif()
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/remote/protocol.cpp PROPERTIES
	COMPILE_DEFINITIONS "EDITOR_VERSION=\"${EDITOR_VERSION}\"")
message(STATUS "Odin version ${EDITOR_VERSION}")
# the commit, for the crash reports (src/core/crash.cpp) next to the version
set(EDITOR_COMMIT "unknown")
if(GIT_FOUND)
	execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
		WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" OUTPUT_VARIABLE EDITOR_GIT_COMMIT
		OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE EDITOR_GIT_COMMIT_RESULT)
	if(EDITOR_GIT_COMMIT_RESULT EQUAL 0 AND EDITOR_GIT_COMMIT)
		set(EDITOR_COMMIT "${EDITOR_GIT_COMMIT}")
	endif()
endif()
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/core/crash.cpp PROPERTIES
	COMPILE_DEFINITIONS "EDITOR_VERSION=\"${EDITOR_VERSION}\";EDITOR_COMMIT=\"${EDITOR_COMMIT}\"")

# Sentry (optional, docs/crash-reporting.md): only with a DSN given at build time
include(cmake/sentry.cmake)
if(ODIN_SENTRY_ENABLED)
	set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/core/crash_upload.cpp PROPERTIES
		COMPILE_DEFINITIONS "${ODIN_SENTRY_SOURCE_DEFINITIONS}")
endif()
# ODIN_SEPARATE_DEBUG_INFO: release builds with -g (not stripped), so the debug information can be
# split off (dsymutil, objcopy --only-keep-debug) and uploaded for symbolicated crash reports
# (scripts/upload_symbols.sh)
option(ODIN_SEPARATE_DEBUG_INFO "Compile with debug information (to split off and upload)" OFF)
if(ODIN_SEPARATE_DEBUG_INFO AND NOT MSVC)
	add_compile_options(-g)
endif()

if(NOT EDITOR_SERVER_ONLY)
# Odin Cloud (docs/cloud.md): Ed25519 checks of the license (Monocypher, BSD-2-Clause / CC0) and
# cloud/odin-cloud.json (public values only) built into the program
add_library(odin_monocypher STATIC
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher/monocypher.c
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher/monocypher-ed25519.c)
target_include_directories(odin_monocypher PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher)
set_target_properties(odin_monocypher PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(MSVC)
	target_compile_options(odin_monocypher PRIVATE /W0)
else()
	target_compile_options(odin_monocypher PRIVATE -w)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/cloud/odin-cloud.json)
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/cloud/odin-cloud.json ODIN_CLOUD_JSON_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," ODIN_CLOUD_JSON_BYTES "${ODIN_CLOUD_JSON_HEX}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/odin_cloud_json.cpp.in
	"// generated from cloud/odin-cloud.json\n#include <string_view>\nnamespace ed::account {\nnamespace { const unsigned char kJson[] = { ${ODIN_CLOUD_JSON_BYTES} 0 }; }\nstd::string_view embedded_cloud_json() { return { reinterpret_cast<const char*>(kJson), sizeof(kJson) - 1 }; }\n}\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/generated/odin_cloud_json.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/odin_cloud_json.cpp COPYONLY)
add_library(odin_cloud_json STATIC ${CMAKE_CURRENT_BINARY_DIR}/generated/odin_cloud_json.cpp)
set_target_properties(odin_cloud_json PROPERTIES POSITION_INDEPENDENT_CODE ON)
# the platform's secret store, random numbers and machine id (src/account/secure_store, crypto, device)
function(odin_link_account target)
	target_link_libraries(${target} PRIVATE odin_monocypher odin_cloud_json)
	if(APPLE)
		target_link_libraries(${target} PRIVATE "-framework Security" "-framework CoreFoundation" "-framework CoreServices" "-framework IOKit")
	elseif(WIN32)
		target_link_libraries(${target} PRIVATE bcrypt advapi32)
	endif()
endfunction()

# ui/ compiled into the executable (src/core/assets.hpp): a release is one file
file(GLOB_RECURSE EDITOR_UI_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ui/*)
set(EDITOR_EMBEDDED_UI ${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_ui.cpp)
add_custom_command(OUTPUT ${EDITOR_EMBEDDED_UI}
	COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/ui -DOUT=${EDITOR_EMBEDDED_UI}
		-P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_files.cmake
	DEPENDS ${EDITOR_UI_FILES} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_files.cmake
	COMMENT "Embedding ui/"
	VERBATIM)

add_executable(editor ${EDITOR_SOURCES} ${EDITOR_EMBEDDED_UI})
target_include_directories(editor PRIVATE src)
target_link_libraries(editor PRIVATE raven::raven vterm editor_libgit2)
odin_link_account(editor) # Odin Cloud: the account, the license (src/account)
# crash reports (src/core/crash): dladdr / DbgHelp; Sentry when a DSN was given
target_link_libraries(editor PRIVATE odin_sentry ${CMAKE_DL_LIBS})
if(WIN32)
	target_link_libraries(editor PRIVATE dbghelp)
endif()
if(ODIN_SENTRY_ENABLED AND ODIN_SENTRY_BACKEND_RESOLVED STREQUAL "crashpad")
	# the out-of-process handler goes next to the executable (packaging scripts copy it too)
	add_dependencies(editor crashpad_handler)
	add_custom_command(TARGET editor POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:crashpad_handler> $<TARGET_FILE_DIR:editor>/
		VERBATIM)
endif()
# the program is odin-editor (odin-editor.exe): `odin` is the Odin language's compiler
set_target_properties(editor PROPERTIES OUTPUT_NAME odin-editor)

if(WIN32)
	# a GUI program: no console window
	set_target_properties(editor PROPERTIES WIN32_EXECUTABLE ON)
	target_compile_definitions(editor PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
	if(MSVC)
		# int main() in a GUI program
		target_link_options(editor PRIVATE /ENTRY:mainCRTStartup)
	endif()
	# UTF-8 as the process code page (paths with accents through narrow strings,
	# getenv, std::filesystem), per-monitor DPI, long paths
	if(MINGW)
		# windres embeds the manifest; one static executable (no libstdc++ / libgcc / winpthread DLLs)
		# windres also embeds the icon (assets/icon.ico) and the version information
		target_sources(editor PRIVATE src/app/odin_editor_mingw.rc)
		if(ODIN_SEPARATE_DEBUG_INFO)
			target_link_options(editor PRIVATE -static -static-libgcc -static-libstdc++)
		else()
			target_link_options(editor PRIVATE -static -static-libgcc -static-libstdc++ $<$<CONFIG:Release>:-s>)
		endif()
		# the libraries MSVC takes from #pragma comment(lib, ...)
		target_link_libraries(editor PRIVATE ws2_32)
	else()
		target_sources(editor PRIVATE src/app/odin_editor.manifest src/app/odin_editor.rc)
	endif()
elseif(APPLE)
	# core/power: the sleep assertion while a session works
	# remote/tree_watcher: FSEvents
	target_link_libraries(editor PRIVATE "-framework IOKit" "-framework CoreFoundation" "-framework CoreServices")
elseif(UNIX AND NOT APPLE)
	# runs on other distributions than the one it was built on
	target_link_options(editor PRIVATE -static-libstdc++ -static-libgcc)
endif()

# Debug builds read the interface from the source tree (saving an .xml reloads the window live);
# other builds use the copy compiled into the executable.
target_compile_definitions(editor PRIVATE $<$<CONFIG:Debug>:EDITOR_UI_DIR="${CMAKE_CURRENT_SOURCE_DIR}/ui">)

# stb_image_write: third-party code, its warnings are not ours
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/core/png_encode.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")

if(MSVC)
	target_compile_options(editor PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
else()
	target_compile_options(editor PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
endif()

install(TARGETS editor RUNTIME DESTINATION .)
# Linux: the menu entry and the icons (assets/linux, made from assets/branding/odin-app-light.svg)
if(UNIX AND NOT APPLE)
	install(FILES assets/linux/odin-editor.desktop DESTINATION share/applications)
	foreach(size 16 24 32 48 64 128 256 512)
		install(FILES assets/linux/hicolor/${size}x${size}/apps/odin-editor.png DESTINATION share/icons/hicolor/${size}x${size}/apps)
	endforeach()
endif()
endif()

# The remote server alone (docs/remote.md): the editor's pure sources without the interface, so it
# runs on a headless machine (no X11, no Vulkan). Packaged as dist/remote/<os>-<arch>/odin-server
# by scripts/package_remote_server.sh; `odin-editor --remote-server` is the same server.
set(EDITOR_REMOTE_SOURCES
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/protocol.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/channel.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/connection.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/devcontainer.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/latency.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/fs_ops.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/tree_watcher.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/server.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/target.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/local_host.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/remote_host.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/remote_pty.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/features/text_search.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/workspace/file_index.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/terminal/pty.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/process.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/files.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/ipc.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/mcp/mcp_server.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/routing.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/net.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/port_forward.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/json.cpp
	# logs and crash reports (docs/crash-reporting.md): the server and the daemon write them too
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/log.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/scrub.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/crash.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/privacy.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/crash_upload.cpp)
# the platform libraries of the remote sources (FSEvents, forkpty, threads)
function(editor_link_remote target)
	find_package(Threads REQUIRED)
	target_link_libraries(${target} PRIVATE Threads::Threads)
	target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS}) # dladdr (src/core/crash)
	if(APPLE)
		target_link_libraries(${target} PRIVATE "-framework CoreFoundation" "-framework CoreServices")
	elseif(UNIX)
		# forkpty: -lutil spelled out (a bare "util" is libgit2's own target of that name)
		target_link_libraries(${target} PRIVATE -lutil)
	endif()
	if(WIN32)
		target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
		target_link_libraries(${target} PRIVATE ws2_32 dbghelp) # port forwarding (src/remote/net), crash reports
	endif()
endfunction()
# the routines' background service on a host (docs/remote.md, "Routines on the host"):
# `odin-server --daemon` of the slim server, without the faces of the teammates (EDITOR_HEADLESS)
set(EDITOR_DAEMON_SOURCES
	${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/daemon.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/daemon_model.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/daemon_client.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/autostart.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/inbox/inbox_model.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/routines/routine_model.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/toml_edit.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/config.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/engine/engine_catalog.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/engine/engine_quick.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/environment.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/power.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/core/png_encode.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/approval_rules.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/builds.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/activity.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/session_model.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/attachments.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/text_fit.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/session/usage_limit.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/ci/ci_model.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/run/docker_model.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/team/teammate.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/hub/hub_model.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/host_routines.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/remote/headless.cpp)
add_executable(odin-server ${CMAKE_CURRENT_SOURCE_DIR}/src/remote/server_main.cpp ${EDITOR_REMOTE_SOURCES} ${EDITOR_DAEMON_SOURCES})
target_include_directories(odin-server PRIVATE src ${CMAKE_CURRENT_SOURCE_DIR}/third_party/raven/include)
target_compile_definitions(odin-server PRIVATE EDITOR_HEADLESS=1)
if(APPLE)
	target_link_libraries(odin-server PRIVATE "-framework IOKit")
endif()
editor_link_remote(odin-server)
target_link_libraries(odin-server PRIVATE odin_sentry)
if(ODIN_SENTRY_ENABLED AND ODIN_SENTRY_BACKEND_RESOLVED STREQUAL "crashpad")
	add_dependencies(odin-server crashpad_handler)
	add_custom_command(TARGET odin-server POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:crashpad_handler> $<TARGET_FILE_DIR:odin-server>/
		VERBATIM)
endif()
if(MSVC)
	target_compile_options(odin-server PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
else()
	target_compile_options(odin-server PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
endif()
if(UNIX AND NOT APPLE)
	target_link_options(odin-server PRIVATE -static-libstdc++ -static-libgcc)
elseif(MINGW)
	target_link_options(odin-server PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# Tests: unit tests of the core (no GPU) and the paste stress test (needs a Vulkan driver).
option(EDITOR_BUILD_TESTS "Build the editor's tests" OFF)
if(EDITOR_BUILD_TESTS AND NOT EDITOR_SERVER_ONLY)
	enable_testing()
	add_subdirectory(tests)
endif()
