# Unit tests of the core: pure code, no window, no GPU (run in CI on every platform).
add_executable(editor_unit_tests
	unit_core.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/config.cpp
	${PROJECT_SOURCE_DIR}/src/core/command_registry.cpp
	${PROJECT_SOURCE_DIR}/src/core/log.cpp
	${PROJECT_SOURCE_DIR}/src/core/scrub.cpp
	${PROJECT_SOURCE_DIR}/src/core/crash.cpp
	${PROJECT_SOURCE_DIR}/src/core/privacy.cpp
	${PROJECT_SOURCE_DIR}/src/core/crash_upload.cpp
	${PROJECT_SOURCE_DIR}/src/core/keybindings.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_quick.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/workspace_roots.cpp
	${PROJECT_SOURCE_DIR}/src/remote/target.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/file_index.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/file_look.cpp
	${PROJECT_SOURCE_DIR}/src/git/git_model.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_index.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_workspace.cpp
	${PROJECT_SOURCE_DIR}/src/session/clips.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/chat_search.cpp
	${PROJECT_SOURCE_DIR}/src/session/skill_use.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/session/markdown.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/link_parse.cpp
	${PROJECT_SOURCE_DIR}/src/lsp/lsp_util.cpp
	${PROJECT_SOURCE_DIR}/src/panels/panel_model.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/team/claude_config.cpp
	${PROJECT_SOURCE_DIR}/src/team/workflow.cpp
	${PROJECT_SOURCE_DIR}/src/team/model_choices.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_unit_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(editor_unit_tests PRIVATE FAKES_DIR="${PROJECT_SOURCE_DIR}/tests/fakes")
target_link_libraries(editor_unit_tests PRIVATE raven::raven)
editor_link_remote(editor_unit_tests)
if(WIN32)
	target_compile_definitions(editor_unit_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_unit_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
set_source_files_properties(${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")
add_test(NAME unit_core COMMAND editor_unit_tests)
# Claude's MCP tools: the protocol against a fake editor, the IPC channel for real
add_executable(editor_mcp_tests
	unit_mcp.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/ipc.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/mcp/mcp_server.cpp
	${PROJECT_SOURCE_DIR}/src/panels/claude_integration.cpp)
target_include_directories(editor_mcp_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
find_package(Threads REQUIRED)
target_link_libraries(editor_mcp_tests PRIVATE Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_mcp_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_mcp_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_mcp COMMAND editor_mcp_tests)
set_tests_properties(unit_mcp PROPERTIES TIMEOUT 60)
# The search scope (workspace/search_scope: rules, matching, persistence, the scan that skips excluded
# folders, the selection's targets) and the Odin Assistant's pure side (assistant/assistant_model)
add_executable(editor_scope_tests
	unit_scope.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/search_scope.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/scope_reach.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/workspace_roots.cpp
	${PROJECT_SOURCE_DIR}/src/remote/target.cpp
	${PROJECT_SOURCE_DIR}/src/features/index_search.cpp
	${PROJECT_SOURCE_DIR}/src/features/text_search.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/file_index.cpp
	${PROJECT_SOURCE_DIR}/src/assistant/assistant_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_scope_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_scope_tests PRIVATE Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_scope_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_scope_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_scope COMMAND editor_scope_tests)
# The Odin Assistant's team and workflow tools (assistant/team_tools): names, engines and models
# resolved, each tool against a fake team in a temporary config folder, the workflow's ops, diffs, Undo
add_executable(editor_assistant_team_tests
	unit_assistant_team.cpp
	${PROJECT_SOURCE_DIR}/src/assistant/team_tools.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/search_scope.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/file_index.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/team/claude_config.cpp
	${PROJECT_SOURCE_DIR}/src/team/workflow.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_assistant_team_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_assistant_team_tests PRIVATE Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_assistant_team_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_assistant_team_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_assistant_team COMMAND editor_assistant_team_tests)
# The Claude hub's pure side: MCP servers, skills, team packs, previews (src/hub/hub_model)
add_executable(editor_hub_tests
	unit_hub.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_hub_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
if(WIN32)
	target_compile_definitions(editor_hub_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_hub_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_hub COMMAND editor_hub_tests)

# Keeping the computer awake, the sleep and stall detection (core/power: the logic, no system call)
add_executable(editor_power_tests unit_power.cpp)
target_include_directories(editor_power_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
if(MSVC)
	target_compile_options(editor_power_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_power COMMAND editor_power_tests)

# Approval rules, the inbox and routines (the logic: no window, no process)
add_executable(editor_automation_tests
	unit_automation.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/inbox/inbox_model.cpp
	${PROJECT_SOURCE_DIR}/src/routines/routine_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_automation_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
if(WIN32)
	target_compile_definitions(editor_automation_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_automation_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_automation COMMAND editor_automation_tests)

# Keyboard shortcuts: keybindings.json, combos, conflicts, overrides (core/keybindings, the registry)
add_executable(editor_keybindings_tests
	unit_keybindings.cpp
	${PROJECT_SOURCE_DIR}/src/core/keybindings.cpp
	${PROJECT_SOURCE_DIR}/src/core/command_registry.cpp
	${PROJECT_SOURCE_DIR}/src/core/log.cpp
	${PROJECT_SOURCE_DIR}/src/core/scrub.cpp
	${PROJECT_SOURCE_DIR}/src/core/crash.cpp
	${PROJECT_SOURCE_DIR}/src/core/privacy.cpp
	${PROJECT_SOURCE_DIR}/src/core/crash_upload.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_keybindings_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_keybindings_tests PRIVATE raven::raven)
editor_link_remote(editor_keybindings_tests)
if(WIN32)
	target_compile_definitions(editor_keybindings_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_keybindings_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_keybindings COMMAND editor_keybindings_tests)

# Paste stress test: needs a window and a Vulkan driver, so it is labelled "gpu"
# (CI runs `ctest -LE gpu`). Locally: ctest -L gpu, or run perf_paste directly.
add_executable(perf_paste perf_paste.cpp)
target_link_libraries(perf_paste PRIVATE raven::raven)
target_compile_definitions(perf_paste PRIVATE EDITOR_FONT_DIR="${PROJECT_SOURCE_DIR}/ui/fonts")
if(MSVC)
	target_compile_options(perf_paste PRIVATE /W4 /utf-8)
endif()
add_test(NAME perf_paste COMMAND perf_paste)
set_tests_properties(perf_paste PROPERTIES LABELS gpu TIMEOUT 600)
# The Agent Client Protocol client against a scripted agent, and Kiro's files (src/engine)
add_executable(editor_acp_tests
	unit_acp.cpp
	${PROJECT_SOURCE_DIR}/src/engine/acp_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/engine/slash_commands.cpp
	${PROJECT_SOURCE_DIR}/src/engine/kiro_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_acp_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_acp_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_acp_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_acp_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
set_source_files_properties(${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")
add_test(NAME unit_acp COMMAND editor_acp_tests)

# How much a session uses, every engine: the cache split, the context window, compactions, the usage
# log's lines (src/session/usage_log, src/engine/context_window, the ACP client's usage)
add_executable(editor_usage_log_tests
	unit_usage_log.cpp
	${PROJECT_SOURCE_DIR}/src/session/usage_log.cpp
	${PROJECT_SOURCE_DIR}/src/engine/context_window.cpp
	${PROJECT_SOURCE_DIR}/src/engine/acp_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/engine/slash_commands.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_usage_log_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_usage_log_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_usage_log_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_usage_log_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_usage_log COMMAND editor_usage_log_tests)

# "Edit Context…": the items of a conversation, their tokens and flags, the quick actions, the rewind, the
# pinned notes, the handoff of only what is kept (src/session/context_edit, src/session/handoff)
add_executable(editor_context_edit_tests
	unit_context_edit.cpp
	${PROJECT_SOURCE_DIR}/src/session/context_edit.cpp
	${PROJECT_SOURCE_DIR}/src/session/handoff.cpp
	${PROJECT_SOURCE_DIR}/src/session/usage_log.cpp
	${PROJECT_SOURCE_DIR}/src/engine/context_window.cpp
	${PROJECT_SOURCE_DIR}/src/engine/acp_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/engine/slash_commands.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_context_edit_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_context_edit_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_context_edit_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_context_edit_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_context_edit COMMAND editor_context_edit_tests)

# The AI engines as data, the engine choice, the handoff to another engine, and a Codex-shaped ACP
# adapter (tests/fakes/fake_codex_acp.py) through the ACP client (src/engine, src/session/handoff)
add_executable(editor_engines_tests
	unit_engines.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_catalog.cpp
	${PROJECT_SOURCE_DIR}/src/engine/node_runtime.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_picker.cpp
	${PROJECT_SOURCE_DIR}/src/team/persona.cpp
	${PROJECT_SOURCE_DIR}/src/session/handoff.cpp
	${PROJECT_SOURCE_DIR}/src/engine/acp_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/engine/slash_commands.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_engines_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(editor_engines_tests PRIVATE FAKES_DIR="${PROJECT_SOURCE_DIR}/tests/fakes")
find_package(Threads REQUIRED)
target_link_libraries(editor_engines_tests PRIVATE raven::raven Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_engines_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_engines_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_engines COMMAND editor_engines_tests)
set_tests_properties(unit_engines PROPERTIES TIMEOUT 120)

# Each engine's own setup (src/engine/engine_setup): what each supports, the CLI calls that change its MCP
# servers (a fake claude / codex / agy / kiro-cli: tests/fakes/fake_mcp_cli.py), each tool's files read
# (fixtures in a temporary home), the integration, the permission mode
add_executable(editor_engine_setup_tests
	unit_engine_setup.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_setup.cpp
	${PROJECT_SOURCE_DIR}/src/engine/mcp_all.cpp
	${PROJECT_SOURCE_DIR}/src/engine/skill_dirs.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_usage.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_catalog.cpp
	${PROJECT_SOURCE_DIR}/src/engine/kiro_model.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp
	${PROJECT_SOURCE_DIR}/src/panels/claude_integration.cpp
	${PROJECT_SOURCE_DIR}/src/team/claude_config.cpp
	${PROJECT_SOURCE_DIR}/src/team/persona.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/team/workflow.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp)
target_include_directories(editor_engine_setup_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(editor_engine_setup_tests PRIVATE FAKES_DIR="${PROJECT_SOURCE_DIR}/tests/fakes")
target_link_libraries(editor_engine_setup_tests PRIVATE raven::raven Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_engine_setup_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_engine_setup_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_engine_setup COMMAND editor_engine_setup_tests)
set_tests_properties(unit_engine_setup PROPERTIES TIMEOUT 120)

# The routines' background service: its logic, its autostart files (written to a temporary folder,
# nothing registered with the system) (src/daemon)
add_executable(editor_daemon_tests
	unit_daemon.cpp
	${PROJECT_SOURCE_DIR}/src/daemon/daemon_model.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_quick.cpp
	${PROJECT_SOURCE_DIR}/src/daemon/autostart.cpp
	${PROJECT_SOURCE_DIR}/src/inbox/inbox_model.cpp
	${PROJECT_SOURCE_DIR}/src/routines/routine_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_daemon_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_daemon_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_daemon_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_daemon_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_daemon COMMAND editor_daemon_tests)

# The New Merge Request sheet's pure side: titles, templates, the target, the glab / gh arguments
# (fake glab / gh scripts record them; no real forge) (src/ci/mr_new)
add_executable(editor_mr_tests
	unit_mr.cpp
	${PROJECT_SOURCE_DIR}/src/ci/mr_new.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_mr_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_mr_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_mr_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_mr_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_mr COMMAND editor_mr_tests)

# "Clone a repository…" without a window (src/git/clone): URLs, folder names, git's progress, the
# errors, glab / gh repository lists (a fake script answers as both) and real clones of a local bare
# repository into a temporary folder, directly and through the fake gh's `repo clone`
add_executable(editor_clone_tests
	unit_clone.cpp
	${PROJECT_SOURCE_DIR}/src/git/clone.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_clone_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(editor_clone_tests PRIVATE FAKES_DIR="${PROJECT_SOURCE_DIR}/tests/fakes")
target_link_libraries(editor_clone_tests PRIVATE raven::raven Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_clone_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_clone_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_clone COMMAND editor_clone_tests)
set_tests_properties(unit_clone PROPERTIES TIMEOUT 120)

# Remote development (src/remote, docs/remote.md): frames, the channel and the server in one process,
# URIs and path mapping, ssh config / WSL parsing, the Hosts, and the whole connection path through a
# local "sh -c" transport with another HOME (the slim server is installed by the bootstrap)
add_executable(editor_remote_tests
	unit_remote.cpp
	${EDITOR_REMOTE_SOURCES}
	${PROJECT_SOURCE_DIR}/src/workspace/workspace_roots.cpp)
target_include_directories(editor_remote_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
editor_link_remote(editor_remote_tests)
add_dependencies(editor_remote_tests odin-server)
# the same version as the server it installs (set on protocol.cpp at the top level, not seen here)
target_compile_definitions(editor_remote_tests PRIVATE REMOTE_SERVER_BINARY="$<TARGET_FILE:odin-server>" EDITOR_VERSION="${EDITOR_VERSION}")
if(MSVC)
	target_compile_options(editor_remote_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_remote COMMAND editor_remote_tests)
set_tests_properties(unit_remote PROPERTIES TIMEOUT 180)

# Remote development, phase 2 (docs/remote.md): git, glab, Claude Code (stream-json, the editor's MCP
# tools forwarded back over the connection) and AI CHANGES on a remote, through the same local
# transport as unit_remote, with fake claude / glab (tests/fakes) on the remote's PATH
add_executable(editor_remote_tools_tests
	unit_remote_tools.cpp
	${EDITOR_REMOTE_SOURCES}
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_index.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp)
target_include_directories(editor_remote_tools_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
editor_link_remote(editor_remote_tools_tests)
target_link_libraries(editor_remote_tools_tests PRIVATE raven::raven)
add_dependencies(editor_remote_tools_tests odin-server)
target_compile_definitions(editor_remote_tools_tests PRIVATE REMOTE_SERVER_BINARY="$<TARGET_FILE:odin-server>"
	EDITOR_VERSION="${EDITOR_VERSION}" FAKES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fakes")
if(MSVC)
	target_compile_options(editor_remote_tools_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_remote_tools COMMAND editor_remote_tools_tests)
set_tests_properties(unit_remote_tools PROPERTIES TIMEOUT 180)

# Remote development, phase 3 (docs/remote.md): which ports listen (/proc/net/tcp, lsof, netstat),
# the ports a program's output announces, a fake language server on the remote with its URIs
# mapped both ways, an HTTP server on the remote found by net/ports and fetched through a forwarded
# local port (several connections, a body over the credit window), the forwarding's lifecycle
add_executable(editor_remote_dev_tests
	unit_remote_dev.cpp
	${EDITOR_REMOTE_SOURCES}
	${PROJECT_SOURCE_DIR}/src/lsp/lsp_util.cpp
	${PROJECT_SOURCE_DIR}/src/debug/dap_client.cpp)
target_include_directories(editor_remote_dev_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
editor_link_remote(editor_remote_dev_tests)
target_link_libraries(editor_remote_dev_tests PRIVATE raven::raven)
add_dependencies(editor_remote_dev_tests odin-server)
target_compile_definitions(editor_remote_dev_tests PRIVATE REMOTE_SERVER_BINARY="$<TARGET_FILE:odin-server>"
	EDITOR_VERSION="${EDITOR_VERSION}" FAKES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fakes")
if(MSVC)
	target_compile_options(editor_remote_dev_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_remote_dev COMMAND editor_remote_dev_tests)
set_tests_properties(unit_remote_dev PROPERTIES TIMEOUT 180)

# Remote development, phase 4 (docs/remote.md): the persistent server (terminals kept across a
# dropped transport and attached again, the scrollback replayed to another client), ping and the
# latency meter, a stale server kept instead of a silent reinstall, the routines service on the host
add_executable(editor_remote_mux_tests
	unit_remote_mux.cpp
	${EDITOR_REMOTE_SOURCES})
target_include_directories(editor_remote_mux_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
editor_link_remote(editor_remote_mux_tests)
add_dependencies(editor_remote_mux_tests odin-server)
target_compile_definitions(editor_remote_mux_tests PRIVATE REMOTE_SERVER_BINARY="$<TARGET_FILE:odin-server>"
	EDITOR_VERSION="${EDITOR_VERSION}" FAKES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fakes")
if(MSVC)
	target_compile_options(editor_remote_mux_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_remote_mux COMMAND editor_remote_mux_tests)
set_tests_properties(unit_remote_mux PROPERTIES TIMEOUT 180)

# Dev Containers (docs/remote.md): devcontainer.json (JSONC, image / Dockerfile / compose), its
# variables, the docker command lines, the exec transport, and the whole path with a fake docker
# (tests/fakes/fake_docker.py) whose `exec -i` runs the bootstrap in a local "container" folder
add_executable(editor_remote_containers_tests
	unit_remote_containers.cpp
	${EDITOR_REMOTE_SOURCES})
target_include_directories(editor_remote_containers_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
editor_link_remote(editor_remote_containers_tests)
add_dependencies(editor_remote_containers_tests odin-server)
target_compile_definitions(editor_remote_containers_tests PRIVATE REMOTE_SERVER_BINARY="$<TARGET_FILE:odin-server>"
	EDITOR_VERSION="${EDITOR_VERSION}" FAKES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fakes")
if(MSVC)
	target_compile_options(editor_remote_containers_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_remote_containers COMMAND editor_remote_containers_tests)
set_tests_properties(unit_remote_containers PROPERTIES TIMEOUT 180)

# Auto-resume after a usage limit: the reset read from Claude Code's words and events, when to
# resume, and a fake `claude` that hits the limit (tests/fakes/fake_claude_limit.py) (session/usage_limit)
add_executable(editor_usage_limit_tests
	unit_usage_limit.cpp
	${PROJECT_SOURCE_DIR}/src/session/usage_limit.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp)
target_include_directories(editor_usage_limit_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(editor_usage_limit_tests PRIVATE FAKES_DIR="${PROJECT_SOURCE_DIR}/tests/fakes")
find_package(Threads REQUIRED)
target_link_libraries(editor_usage_limit_tests PRIVATE Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_usage_limit_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_usage_limit_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_usage_limit COMMAND editor_usage_limit_tests)
set_tests_properties(unit_usage_limit PROPERTIES TIMEOUT 120)

# The repositories' status engine (git/status_engine): discovery and its cache, the mtime gate,
# libgit2 against `git status --porcelain=v2` on real repositories, the workers under load
# (scratch repositories in $SCANX_DIR, default <temp>/scanx/unit). bench_git_status: the
# benchmark of 80 generated repositories (not a test: run it by hand).
set(EDITOR_GIT_STATUS_SOURCES
	${PROJECT_SOURCE_DIR}/src/git/status_engine.cpp
	${PROJECT_SOURCE_DIR}/src/git/git_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp)
foreach(target editor_git_status_tests bench_git_status)
	if(target STREQUAL "editor_git_status_tests")
		add_executable(${target} unit_git_status.cpp ${EDITOR_GIT_STATUS_SOURCES})
	else()
		add_executable(${target} bench_git_status.cpp ${EDITOR_GIT_STATUS_SOURCES})
	endif()
	target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
	find_package(Threads REQUIRED)
	target_link_libraries(${target} PRIVATE editor_libgit2 Threads::Threads)
	if(WIN32)
		target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
	endif()
	if(MSVC)
		target_compile_options(${target} PRIVATE /W4 /utf-8 /permissive-)
	endif()
endforeach()
add_test(NAME unit_git_status COMMAND editor_git_status_tests)
set_tests_properties(unit_git_status PROPERTIES TIMEOUT 300)

# The bottom panel's tabs: what closing one does (kept pages hidden, handlers asked, the panel
# folding with its last tab), on Raven's headless backend (src/app/bottom_panel)
add_executable(editor_bottom_panel_tests
	unit_bottom_panel.cpp
	${PROJECT_SOURCE_DIR}/src/app/bottom_panel.cpp)
target_include_directories(editor_bottom_panel_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_bottom_panel_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_bottom_panel_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_bottom_panel_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_bottom_panel COMMAND editor_bottom_panel_tests)

# The Agents Board (src/board): tasks read from transcripts (main agent, subagents, background work),
# commits / builds / tests / MRs in Bash steps, outcomes, exports, the index on disk and its
# incremental update
add_executable(editor_board_tests
	unit_board.cpp
	${PROJECT_SOURCE_DIR}/src/board/board_model.cpp
	${PROJECT_SOURCE_DIR}/src/board/board_index.cpp
	${PROJECT_SOURCE_DIR}/src/board/background_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_index.cpp
	${PROJECT_SOURCE_DIR}/src/session/usage_limit.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_board_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_board_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_board_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_board_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_board COMMAND editor_board_tests)

# "AI: Token Usage…" (src/analytics): the turn log read tolerantly, the aggregation, the workflow-health
# insights, the history estimated from transcripts, the "Get Feedback" prompt and its cached answer
add_executable(editor_usage_tests
	unit_usage_model.cpp
	${PROJECT_SOURCE_DIR}/src/analytics/usage_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_usage_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
if(WIN32)
	target_compile_definitions(editor_usage_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_usage_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_usage_model COMMAND editor_usage_tests)

# The embedded browser's pure side (src/browser): WebSocket framing, the DevTools protocol's ids and
# events, selectors, source candidates, source maps, link routing; end to end against a headless
# Chrome / Edge / Chromium when one is installed (skipped otherwise; EDITOR_NO_BROWSER=1 skips it too)
add_executable(editor_browser_tests
	unit_browser.cpp
	${PROJECT_SOURCE_DIR}/src/browser/websocket.cpp
	${PROJECT_SOURCE_DIR}/src/browser/cdp.cpp
	${PROJECT_SOURCE_DIR}/src/browser/frames.cpp
	${PROJECT_SOURCE_DIR}/src/browser/chrome.cpp
	${PROJECT_SOURCE_DIR}/src/browser/picker.cpp
	${PROJECT_SOURCE_DIR}/src/browser/inspect.cpp
	${PROJECT_SOURCE_DIR}/src/browser/resolver.cpp
	${PROJECT_SOURCE_DIR}/src/browser/links.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/remote/net.cpp
	${PROJECT_SOURCE_DIR}/src/features/text_search.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/file_index.cpp)
target_include_directories(editor_browser_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
find_package(Threads REQUIRED)
target_link_libraries(editor_browser_tests PRIVATE Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_browser_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
	target_link_libraries(editor_browser_tests PRIVATE ws2_32)
endif()
if(MSVC)
	target_compile_options(editor_browser_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_browser COMMAND editor_browser_tests)
set_tests_properties(unit_browser PROPERTIES TIMEOUT 180)

# Session names (src/session/session_model): titles derived from first prompts, the user's name over the
# engine's over the derived one, Claude Code's title lines (through the session index), sessions.tsv
add_executable(editor_session_names_tests
	unit_session_names.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_index.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/session/usage_limit.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_session_names_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_session_names_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_session_names_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_session_names_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_session_names COMMAND editor_session_names_tests)

# Crash reports and logs (docs/crash-reporting.md): the scrubber, the log's rotation, the report's
# text, the unseen marker, the problem-report zip, the consent file (core/scrub, log, crash, privacy)
add_executable(editor_crash_tests
	unit_crash.cpp
	${PROJECT_SOURCE_DIR}/src/core/log.cpp
	${PROJECT_SOURCE_DIR}/src/core/scrub.cpp
	${PROJECT_SOURCE_DIR}/src/core/crash.cpp
	${PROJECT_SOURCE_DIR}/src/core/privacy.cpp
	${PROJECT_SOURCE_DIR}/src/core/crash_upload.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_crash_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
editor_link_remote(editor_crash_tests)
if(MSVC)
	target_compile_options(editor_crash_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_crash COMMAND editor_crash_tests)
# the deliberate crash end to end: `odin-server --crash-test` dies, a report is in its crashes folder
add_test(NAME crash_end_to_end COMMAND ${CMAKE_COMMAND} -DSERVER=$<TARGET_FILE:odin-server> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/crash-e2e
	-P ${PROJECT_SOURCE_DIR}/tests/crash_end_to_end.cmake)
set_tests_properties(crash_end_to_end PROPERTIES TIMEOUT 60)

# Odin Cloud's client side (src/account, docs/cloud.md): crypto, PKCE / URLs, the license, the secure
# store, the account against a fake backend, the Team Workspace's local side. With ODIN_CLOUD=emulator
# it also runs end to end against the Firebase emulators (cloud/: npm run test:e2e:cpp).
add_executable(editor_account_tests
	unit_account.cpp
	${PROJECT_SOURCE_DIR}/src/account/crypto.cpp
	${PROJECT_SOURCE_DIR}/src/account/license.cpp
	${PROJECT_SOURCE_DIR}/src/account/oauth.cpp
	${PROJECT_SOURCE_DIR}/src/account/http.cpp
	${PROJECT_SOURCE_DIR}/src/account/secure_store.cpp
	${PROJECT_SOURCE_DIR}/src/account/cloud_config.cpp
	${PROJECT_SOURCE_DIR}/src/account/firebase_api.cpp
	${PROJECT_SOURCE_DIR}/src/account/account_core.cpp
	${PROJECT_SOURCE_DIR}/src/account/account_view.cpp
	${PROJECT_SOURCE_DIR}/src/account/device.cpp
	${PROJECT_SOURCE_DIR}/src/account/team_workspace.cpp
	${PROJECT_SOURCE_DIR}/src/session/approval_rules.cpp
	${PROJECT_SOURCE_DIR}/src/routines/routine_model.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_account_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
odin_link_account(editor_account_tests)
target_link_libraries(editor_account_tests PRIVATE Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_account_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_account_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_account COMMAND editor_account_tests)
set_tests_properties(unit_account PROPERTIES TIMEOUT 120)

# Multi-engine orchestration (src/flow, docs/flows.md): flow YAML and validation, the graph and its
# layout, the handoff package, the done signals, budgets and loops; delegations and flows with fake
# engines (tests/fakes/fake_flow_agent.py: Claude stream-json and ACP) and fan-outs in git worktrees;
# skills across engines (each engine's Setup over a temporary home, the roster, the handoffs)
add_executable(editor_flow_tests
	unit_flows.cpp
	${PROJECT_SOURCE_DIR}/src/flow/flow_yaml.cpp
	${PROJECT_SOURCE_DIR}/src/flow/flow_model.cpp
	${PROJECT_SOURCE_DIR}/src/flow/orchestrator.cpp
	${PROJECT_SOURCE_DIR}/src/flow/worktrees.cpp
	${PROJECT_SOURCE_DIR}/src/mcp/mcp_server.cpp
	${PROJECT_SOURCE_DIR}/src/core/ipc.cpp
	${PROJECT_SOURCE_DIR}/src/panels/claude_integration.cpp
	${PROJECT_SOURCE_DIR}/src/engine/acp_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_catalog.cpp
	${PROJECT_SOURCE_DIR}/src/engine/slash_commands.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/team/claude_config.cpp
	${PROJECT_SOURCE_DIR}/src/team/persona.cpp
	${PROJECT_SOURCE_DIR}/src/team/workflow.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_setup.cpp
	${PROJECT_SOURCE_DIR}/src/engine/kiro_model.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_flow_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(editor_flow_tests PRIVATE FAKES_DIR="${PROJECT_SOURCE_DIR}/tests/fakes")
target_link_libraries(editor_flow_tests PRIVATE raven::raven Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_flow_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_flow_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
set_source_files_properties(${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")
add_test(NAME unit_flows COMMAND editor_flow_tests)
set_tests_properties(unit_flows PROPERTIES TIMEOUT 240)

# Agent-to-agent messages and per-teammate queues (src/agentmsg, docs/flows.md "Agent messages &
# queues"): the queue store and its crash-safe files, routing (a running session vs the queue),
# loop protection, the MCP tools' contracts, and cross-engine with the fake engines behind flow's
# orchestrator (tests/fakes/fake_flow_agent.py)
add_executable(editor_agentmsg_tests
	unit_agentmsg.cpp
	${PROJECT_SOURCE_DIR}/src/agentmsg/agent_queue.cpp
	${PROJECT_SOURCE_DIR}/src/agentmsg/messages.cpp
	${PROJECT_SOURCE_DIR}/src/flow/flow_yaml.cpp
	${PROJECT_SOURCE_DIR}/src/flow/flow_model.cpp
	${PROJECT_SOURCE_DIR}/src/flow/orchestrator.cpp
	${PROJECT_SOURCE_DIR}/src/flow/worktrees.cpp
	${PROJECT_SOURCE_DIR}/src/mcp/mcp_server.cpp
	${PROJECT_SOURCE_DIR}/src/core/ipc.cpp
	${PROJECT_SOURCE_DIR}/src/panels/claude_integration.cpp
	${PROJECT_SOURCE_DIR}/src/engine/acp_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/engine/engine_catalog.cpp
	${PROJECT_SOURCE_DIR}/src/engine/slash_commands.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp
	${PROJECT_SOURCE_DIR}/src/core/process.cpp
	${PROJECT_SOURCE_DIR}/src/core/png_encode.cpp
	${PROJECT_SOURCE_DIR}/src/git/merge3.cpp
	${PROJECT_SOURCE_DIR}/src/session/session_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_protocol.cpp
	${PROJECT_SOURCE_DIR}/src/session/tool_patterns.cpp
	${PROJECT_SOURCE_DIR}/src/session/attachments.cpp
	${PROJECT_SOURCE_DIR}/src/session/activity.cpp
	${PROJECT_SOURCE_DIR}/src/session/builds.cpp
	${PROJECT_SOURCE_DIR}/src/ci/ci_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/docker_model.cpp
	${PROJECT_SOURCE_DIR}/src/run/run_model.cpp
	${PROJECT_SOURCE_DIR}/src/session/ai_changes.cpp
	${PROJECT_SOURCE_DIR}/src/session/agent_summary.cpp
	${PROJECT_SOURCE_DIR}/src/session/text_fit.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/team/teammate.cpp
	${PROJECT_SOURCE_DIR}/src/hub/hub_model.cpp)
target_include_directories(editor_agentmsg_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(editor_agentmsg_tests PRIVATE FAKES_DIR="${PROJECT_SOURCE_DIR}/tests/fakes")
target_link_libraries(editor_agentmsg_tests PRIVATE raven::raven Threads::Threads)
if(WIN32)
	target_compile_definitions(editor_agentmsg_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_agentmsg_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_agentmsg COMMAND editor_agentmsg_tests)
set_tests_properties(unit_agentmsg PROPERTIES TIMEOUT 240)

# the sidebar's layout (Settings › Sidebar) and LIVE AGENTS' event log
add_executable(editor_sidebar_tests
	unit_sidebar.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/sidebar_layout.cpp
	${PROJECT_SOURCE_DIR}/src/panels/panel_model.cpp
	${PROJECT_SOURCE_DIR}/src/core/config.cpp
	${PROJECT_SOURCE_DIR}/src/core/toml_edit.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_sidebar_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(editor_sidebar_tests PRIVATE raven::raven)
if(WIN32)
	target_compile_definitions(editor_sidebar_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_sidebar_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_sidebar COMMAND editor_sidebar_tests)

# WORKSPACES (several per window, one shown): default names "Workspace N", list operations, which
# workspace a session belongs to, workspaces.json read back, a .ced-workspace file's name (src/workspace/workspace_list)
add_executable(editor_workspaces_tests
	unit_workspaces.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/workspace_list.cpp
	${PROJECT_SOURCE_DIR}/src/workspace/workspace_roots.cpp
	${PROJECT_SOURCE_DIR}/src/remote/target.cpp
	${PROJECT_SOURCE_DIR}/src/core/files.cpp
	${PROJECT_SOURCE_DIR}/src/core/json.cpp)
target_include_directories(editor_workspaces_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
if(WIN32)
	target_compile_definitions(editor_workspaces_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if(MSVC)
	target_compile_options(editor_workspaces_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
add_test(NAME unit_workspaces COMMAND editor_workspaces_tests)
