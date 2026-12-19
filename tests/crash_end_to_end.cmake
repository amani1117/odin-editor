# The crash handler end to end (docs/crash-reporting.md): `odin-server --crash-test=<how>` in a home of
# its own dies, and its crashes folder holds a report naming what happened, with a stack and the log.
# Quietly: the handler ends the process with _exit() after the report (ODIN_CRASH_TEST_QUIET), so the
# system's crash reporter shows no dialog.
#   cmake -DSERVER=<odin-server> -DWORK=<scratch folder> -P crash_end_to_end.cmake
file(REMOVE_RECURSE "${WORK}")
foreach(how segv abort terminate)
	set(home "${WORK}/${how}/home")
	file(MAKE_DIRECTORY "${home}")
	execute_process(COMMAND ${CMAKE_COMMAND} -E env --unset=ODIN_IPC --unset=ODIN_SESSION --unset=CUSTOM_EDITOR_IPC
			--unset=CUSTOM_EDITOR_SESSION "HOME=${home}" "XDG_CONFIG_HOME=${home}/.config" "APPDATA=${home}/AppData" ODIN_NO_NOTIFY=1
			ODIN_ALLOW_CRASH_TEST=1 ODIN_CRASH_TEST_QUIET=1 ODIN_NO_CRASH_UPLOAD=1
			"${SERVER}" "--crash-test=${how}"
		RESULT_VARIABLE code OUTPUT_QUIET ERROR_VARIABLE err)
	if(code EQUAL 0)
		message(FATAL_ERROR "${how}: the process did not crash")
	endif()
	file(GLOB reports "${home}/.config/odin/logs/crashes/*_server_*.txt" "${home}/AppData/odin/logs/crashes/*_server_*.txt")
	list(LENGTH reports count)
	if(NOT count EQUAL 1)
		message(FATAL_ERROR "${how}: expected one report, found ${count} (exit ${code}; stderr: ${err})")
	endif()
	file(READ "${reports}" text)
	set(expect "Stack trace" "Version:     odin-editor" "deliberate crash (${how}) requested" "(end of report)")
	if(how STREQUAL "segv" AND CMAKE_HOST_WIN32)
		list(APPEND expect "EXCEPTION_ACCESS_VIOLATION") # a structured exception there, not a signal
	elseif(how STREQUAL "segv")
		list(APPEND expect "SIGSEGV")
	elseif(how STREQUAL "abort" AND CMAKE_HOST_WIN32)
		list(APPEND expect "abort()") # the CRT's abort hook reports it, not a signal
	elseif(how STREQUAL "abort")
		list(APPEND expect "SIGABRT")
	elseif(CMAKE_HOST_WIN32)
		# MSVC keeps std::set_terminate per thread: an uncaught exception on another thread ends in
		# abort(), which the report still records with its stack
		list(APPEND expect "abort()")
	else()
		list(APPEND expect "std::terminate" "deliberate crash test (an uncaught exception)")
	endif()
	foreach(part IN LISTS expect)
		string(FIND "${text}" "${part}" at)
		if(at EQUAL -1)
			message(FATAL_ERROR "${how}: the report lacks \"${part}\":\n${text}")
		endif()
	endforeach()
	# the home folder never appears as itself
	string(FIND "${text}" "${home}" at)
	if(NOT at EQUAL -1)
		message(FATAL_ERROR "${how}: the report names the home folder:\n${text}")
	endif()
	message(STATUS "${how}: ${reports}")
endforeach()
file(REMOVE_RECURSE "${WORK}")
