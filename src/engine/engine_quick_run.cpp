// Running a quick prompt (engine_quick.hpp): the PATH, the registry's names, a worker thread.
#include "core/files.hpp"
#include "core/process.hpp"
#include "core/raven.hpp"
#include "engine/engine.hpp"
#include "engine/engine_quick.hpp"

#include <atomic>
#include <chrono>
#include <format>
#include <system_error>

namespace ed::engine {

QuickCommand quick_command_for(const std::string& engine_id, const QuickRequest& request) {
	Registry& registry = Registry::get();
	const std::string id = engine_id.empty() ? registry.default_id() : engine_id;
	QuickEnv env;
	env.which = [](const std::string& program) { return Process::which(program); };
	env.name_of = [&registry](const std::string& e) { return registry.short_name(e); };
	env.profiles = registry.profiles();
	env.default_id = registry.default_id();
	return quick_command(id, request, env);
}

QuickResult run_quick(const QuickCommand& command, const fs::path& cwd) {
	QuickResult res;
	res.engine_id = command.engine_id;
	res.name = command.name;
	if (!command.error.empty() || command.argv.empty()) {
		res.error = command.error.empty() ? std::string("Nothing to run.") : command.error;
		return res;
	}
	std::error_code ec;
	fs::create_directories(cwd, ec);
	std::vector<std::string> argv = command.argv;
	fs::path out_file;
	if (command.output_file) {
		static std::atomic<unsigned> counter { 0 };
		const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
		out_file = cwd / std::format("quick-{}-{}.txt", now, ++counter);
		for (std::string& a : argv)
			if (a == kQuickOutFile) a = files::generic(out_file);
	}
	const ProcessResult r = Process::run(argv, cwd, command.input);
	res.started = r.started;
	std::string answer = r.out;
	if (!out_file.empty()) {
		std::string text;
		if (files::read(out_file, text)) answer = text;
		fs::remove(out_file, ec);
	}
	res.text = quick_clean_output(command.engine_id, answer);
	res.ok = r.started && r.exit_code == 0 && !res.text.empty();
	if (!res.ok) {
		std::string err = quick_clean_output(command.engine_id, r.err.empty() ? r.out : r.err);
		if (err.size() > 300) err = "\xE2\x80\xA6" + err.substr(err.size() - 300);
		res.error = !r.started ? std::format("{} did not start ({} is not on the PATH?).", command.name, command.argv.front())
					: err.empty() ? std::format("{} gave no answer.", command.name)
								  : err;
	}
	return res;
}

QuickCommand quick_prompt_async(const std::string& engine_id, const QuickRequest& request, const fs::path& cwd, std::function<void(QuickResult)> done) {
	QuickCommand command = quick_command_for(engine_id, request);
	if (!command.error.empty()) return command;
	run_async_slow([command, cwd, done = std::move(done)] {
		QuickResult result = run_quick(command, cwd);
		post_ui([done, result = std::move(result)]() mutable { done(std::move(result)); });
	});
	return command;
}

} // namespace ed::engine
