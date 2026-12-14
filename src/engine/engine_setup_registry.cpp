// engine::setup_of: the Setup of a registered engine, with the profile Settings gave it (the
// registry is the running editor's; tests make theirs with make_setup)
#include "engine/engine.hpp"
#include "engine/engine_setup.hpp"

namespace ed::engine {

std::shared_ptr<const Setup> setup_of(const std::string& id) {
	for (const auto& e : Registry::get().all()) {
		if (e->id() != id) continue;
		if (const EngineProfile* p = e->profile_of()) return make_setup(*p);
	}
	const std::vector<EngineProfile> builtin = builtin_profiles();
	if (const EngineProfile* p = find_profile(builtin, id)) return make_setup(*p);
	EngineProfile unknown;
	unknown.id = id;
	unknown.name = id;
	unknown.command = id;
	return make_setup(unknown);
}

} // namespace ed::engine
