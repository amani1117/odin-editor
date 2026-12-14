#include "assistant/team_store.hpp"

#include "app/editor_app.hpp"
#include "engine/engine.hpp"
#include "engine/engine_catalog.hpp"
#include "engine/engine_detect.hpp"
#include "flow/flow_center.hpp"
#include "team/model_choices.hpp"
#include "team/team.hpp"

#include <algorithm>

namespace ed::assistant {

namespace {

class AppTeamStore final : public TeamStore {
public:
	explicit AppTeamStore(EditorApp& app) : app_(app) {}

	std::vector<team::Teammate> members() const override { return app_.team().members(); }
	bool owns_file(const team::Teammate& t) const override { return app_.team().owns_file(t); }
	bool overridden(const std::string& id) const override { return app_.team().overridden(id); }
	bool starter_pack() const override { return app_.team().starter_pack(); }
	std::string default_engine() const override { return engine::Registry::get().default_id(); }

	std::vector<EngineInfo> engines(bool refresh, const std::string& only) override {
		std::vector<EngineInfo> out;
		engine::Registry& reg = engine::Registry::get();
		FlowCenter& flows = app_.flows();
		for (const auto& e : reg.all()) {
			const engine::EngineProfile* p = e->profile_of();
			const std::string id = e->id();
			// a legacy engine (the old Gemini CLI) only when it is there
			if (p && !p->legacy.empty() && !e->available()) continue;
			EngineInfo i;
			i.id = id;
			i.name = e->name();
			i.short_name = reg.short_name(id);
			i.command = p ? p->command : id;
			i.installed = e->available();
			const engine::Detection d = engine::Detector::get().of(id);
			using S = engine::Detection::State;
			i.state = !i.installed || d.state == S::Missing ? "missing"
				: d.state == S::NeedsLogin                  ? "needs-login"
				: d.state == S::Ready                       ? "ready"
				: d.state == S::Checking                    ? "checking"
															: "unknown";
			if (p) {
				i.login = p->login;
				i.install = p->install;
			}
			const bool ask = refresh && i.installed && (only.empty() || only == id);
			for (const auto& m : flows.models_of(id, ask)) i.models.push_back({ m.value, m.label, m.resolved });
			i.models_listed = !i.models.empty();
			if (i.models.empty() && p) {
				for (const auto& m : p->models) i.models.push_back({ m, m, "" });
			}
			// the profile's aliases (Claude Code's fable, opus, sonnet, haiku) always work, listed or not
			if (p) {
				for (const auto& [value, label] : p->model_aliases) {
					const bool has = std::any_of(i.models.begin(), i.models.end(), [&](const EngineModelInfo& x) { return x.value == value; });
					if (!has) i.models.push_back({ value, label, "" });
				}
			}
			const FlowCenter::ModelsState st = flows.models_state(id);
			i.models_loading = st.loading;
			i.models_error = st.error;
			i.is_default = id == reg.default_id();
			out.push_back(std::move(i));
		}
		return out;
	}

	bool set_engine_model(const std::string& id, const std::string& engine, const std::string& model, std::string& error) override {
		return app_.team().set_engine_model(id, engine, model, error);
	}
	bool set_enabled(const std::string& id, bool enabled, std::string& error) override { return app_.team().set_enabled(id, enabled, error); }
	bool save(const team::Teammate& t, std::string& error, bool write_definition) override { return app_.team().save(t, error, write_definition); }
	fs::path personal_file(const std::string& id) const override { return Team::personal_file(id); }
	std::vector<fs::path> files_of(const std::string& id) const override {
		std::vector<fs::path> out = { Team::personal_file(id), Team::looks_file() };
		if (const team::Teammate* t = app_.team().find(id); t && !t->file.empty() && t->file != out.front()) out.push_back(t->file);
		return out;
	}
	void reload() override { app_.team().reload(); }
	const team::WorkflowProfile* workflow() override { return app_.team().read_workflow(); }
	bool set_workflow(const team::WorkflowProfile& p, std::string& error) override { return app_.team().edit_workflow(team::profile_json(p), error); }
	std::vector<team::EngineSkills> engine_skills() const override { return app_.team().engine_skills(); }
	std::string config_engine_name() const override { return app_.team().config_engine_name(); }

private:
	EditorApp& app_;
};

} // namespace

std::unique_ptr<TeamStore> app_team_store(EditorApp& app) { return std::make_unique<AppTeamStore>(app); }

} // namespace ed::assistant
