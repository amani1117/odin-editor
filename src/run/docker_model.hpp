// Docker, the pure part (no widgets, no processes): the lines of `docker ps -a`, `docker stats`,
// `docker events` and `docker inspect` (all with --format '{{json .}}'), the shell commands that
// build images or start containers, and a build's progress read from its output (BuildKit's
// "#7 [stage 3/9] RUN ...", the legacy builder's "Step 3/9 : ...", "ERROR: failed to solve").
// run/containers_center.cpp shows them; session/builds.cpp uses the command detection.
#pragma once

#include "run/run_model.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::run {

struct Container {
	std::string id;          // the short id docker ps prints
	std::string name;        // "shop-api-1"
	std::string image;
	std::string state;       // running, exited, restarting, paused, created, dead
	std::string status;      // "Up 3 minutes (healthy)", "Exited (1) 2 hours ago"
	std::string health;      // healthy, unhealthy, starting ("" no health check)
	std::string running_for; // "3 minutes ago"
	std::vector<std::string> ports; // "8080->80/tcp" (published ones), unique
	std::vector<int> host_ports;    // 8080: http://localhost:8080
	std::map<std::string, std::string> labels;
	std::string project;     // com.docker.compose.project ("" a standalone container)
	std::string project_dir; // com.docker.compose.project.working_dir
	std::string service;     // com.docker.compose.service
	int exit_code = -1;      // from "Exited (N)"

	bool live() const { return state == "running" || state == "restarting" || state == "paused"; }
	// what wants a look: unhealthy, restarting, dead, exited with an error
	bool problem() const { return health == "unhealthy" || state == "restarting" || state == "dead" || (state == "exited" && exit_code > 0); }
	// for sorting: problems first, then running, then the rest
	int rank() const;
};

// one JSON object per line (docker ps -a --format '{{json .}}'); lines that are no object are left out
std::vector<Container> parse_docker_ps(std::string_view output);
// "Up 3 minutes (healthy)" -> healthy; "(health: starting)" -> starting
std::string health_of(std::string_view status);
// "Exited (137) 3 minutes ago" -> 137, else -1
int exit_code_of_status(std::string_view status);
// "0.0.0.0:8080->80/tcp, :::8080->80/tcp, 5432/tcp": the published ones, unique
void parse_ports(std::string_view ports, std::vector<std::string>& published, std::vector<int>& host_ports);
// "a=b,c=d" (a value may hold '=' and, in docker's own output, no ',')
std::map<std::string, std::string> parse_labels(std::string_view labels);

struct ContainerStats {
	std::string id, name;
	std::string cpu;      // "0.53%"
	std::string memory;   // "41.2MiB / 7.6GiB"
	std::string memory_percent;
};
std::vector<ContainerStats> parse_docker_stats(std::string_view output);

struct DockerEvent {
	std::string type;    // container, image, network...
	std::string action;  // start, die, health_status, destroy...
	std::string id;      // the full id
	std::string name;    // the container's name
	std::string project; // its compose project
	std::string health;  // health_status: healthy / unhealthy
	int exit_code = -1;  // die: exitCode
};
std::optional<DockerEvent> parse_docker_event(std::string_view line);
// does an event change what docker ps shows (start, die, health, create, destroy, rename...)
bool changes_list(const DockerEvent& e);

// `docker inspect <id>`: its bind mounts and volumes (Source -> Destination)
std::vector<Volume> parse_inspect_mounts(std::string_view json);

// what a shell command does with docker (its segments: && || ; | newlines, a "cd" followed)
enum class DockerCommand { None, Build, Up, Run, Start };
struct DockerLaunch {
	DockerCommand kind = DockerCommand::None;
	bool build = false;                // also builds (docker compose up --build, docker build)
	bool compose = false;              // docker compose / docker-compose
	std::string cwd;                   // where it runs (after "cd x &&")
	std::string project;               // compose: -p / --project-name ("" the folder's name)
	std::vector<std::string> files;    // compose: -f files
	std::vector<std::string> services; // compose up a b / docker start a b
	std::string name;                  // docker run --name x
	std::string segment;               // the docker part of the command
};
// the first docker segment that builds or starts something
DockerLaunch docker_launch(std::string_view command, const std::string& cwd);
DockerCommand docker_command_kind(std::string_view command);
// the compose project of a folder, as docker compose names it (lowercase, [a-z0-9_-])
std::string compose_project_name(std::string_view folder);

// a docker build's progress, read from what it printed so far
struct BuildProgress {
	bool docker = false;   // the output is a docker build's
	int step = 0;          // steps done (cached ones included)
	int total = 0;         // the steps of every stage
	int cached = 0;
	std::string current;   // the step running now ("[build 4/6] RUN go mod download")
	bool failed = false;
	std::string failed_step; // "[build 6/6] RUN go build ./..."
	std::string error;       // the step's own error lines, then failed to solve's message
	std::string dockerfile;  // "Dockerfile" (as written)
	int dockerfile_line = 0;
	std::string summary() const; // "step 7/15 · cached 4"
};
BuildProgress parse_build_progress(std::string_view output);

// "shop (23) · 22 healthy · 1 unhealthy"
std::string group_summary(std::string_view name, const std::vector<const Container*>& containers);

} // namespace ed::run
