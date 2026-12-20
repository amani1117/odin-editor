# Contributing to Odin

## Before you start

Odin is a C++20 app built with CMake.

The README has an overview of the app. Issues labelled with `good first issue` are a good start for beginners.

The steps given were tested on Ubuntu 24.04.

## Setting up (Linux)

GCC 13 or newer is needed, CMake and Git.

Install commands:
```sh
sudo apt-get update
sudo apt-get install -y cmake ninja-build g++ pkg-config libvulkan-dev mesa-vulkan-drivers libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libwayland-dev libxkbcommon-dev
```
Raven is a separate project (a graphics library) on which Odin is built.

It lives in the folder `third_party/raven` but it isn't downloaded automatically when cloned so we need to run the following submodule command.

```sh
git submodule update --init --recursive
```

If `third_party/raven` is empty, that step was skipped and the build will fail.

## Building with tests

To prepare the build and apply the patches to Raven:
```sh
cmake -S . -B build-tests -G Ninja -DCMAKE_BUILD_TYPE=Release -DEDITOR_BUILD_TESTS=ON
```
Lines like `Could NOT find OpenSSL` or `Could NOT find GSSAPI` are normal and harmless.

Version number may show `-dirty` because the Raven patches change `third_party/raven`.

Do not commit that folder.

```sh
cmake --build build-tests
```

The first build has over a thousand steps and takes several minutes. Compiler warnings are normal.

## Running the tests

Run the tests:
```sh
ctest --test-dir build-tests -LE gpu
```

`-LE gpu` skips the tests that need a graphics driver.

If one fails, you can re-run it alone with:
```sh
ctest --test-dir build-tests -R unit_remote --output-on-failure
```
Replace `unit_remote` with the name of the failing test.

A test can occasionally fail in a full run and pass when re-run on its own (`unit_remote` did for me), so some tests may be timing-sensitive.

## Headless runs and screenshots

The editor can run without anyone using it, for screenshots and UI tests.

`EDITOR_FRAMES=N` makes it draw N frames and exit, and `EDITOR_CAPTURE` names the file where the last frame is saved:

```sh
EDITOR_FRAMES=5 EDITOR_CAPTURE=shot.ppm ./build-tests/odin-editor
```

The result is a `.ppm` file which most image viewers cannot open.
To convert it, install ImageMagick and run `convert shot.ppm shot.png` (newer installs use `magick`).

`EDITOR_RUN` drives the editor with a comma-separated list of commands.

`wait` holds the rest of the list back by 30 frames. The run must last long enough for the commands to start.
If no screenshot appears, the run probably ended before the commands ran. Increase `EDITOR_FRAMES`.

Working example:
```sh
EDITOR_FRAMES=100 EDITOR_RUN="file:README.md,wait,shot:/tmp/readme.ppm" ./build-tests/odin-editor
```

Run these commands from the repository root, because the paths are relative.

The first example writes `shot.ppm` into the repo folder, so delete it before you commit.

List of commands seen in the source code:
- `shot:<path>` saves a screenshot
- `file:<path>` opens a file
- `wait` waits 30 frames
- `pause:<ms>` waits in real time
- `type:<text>` types into the focused field
- `size:<w>:<h>` sets the window size

## Working with Raven patches

The editor changes Raven through numbered files in `patches/raven/`.

The patches are applied in numbered order when CMake configures, a patch that is already applied is skipped, and a patch that can't be applied stops the configure with an error.

Don't commit the changes inside `third_party/raven`.

Follow the numbering of the existing patches and ask the maintainer in the issue if you are unsure.

## Code style and layout

The repo has no formatter config, so match the surrounding code.

The code layout is described in the [Architecture section of docs/reference.md](docs/reference.md#architecture).

## Commits and pull requests

Commit messages use `type(scope): description`. For example:

```
fix(raven): a macOS window closed from its own mouse event no longer crashes
feat(engines): Odin is cross-engine end to end
docs: README with Odin, new screenshots and the current features
```

Add files by name (`git add <file>`), not with `git add .`, so the Raven changes stay out of your commit.

Run the tests before opening a PR. CI isn't running at the moment, as the project docs say.

In the PR description, say what you changed and why, and write `Fixes #<number>` if there is an issue.