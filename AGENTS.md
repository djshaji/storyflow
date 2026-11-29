# Repository Guidelines

## Project Structure & Module Organization

StoryFlow is a native Linux fiction editor built with C++17 and GTK 3. The editor UI and actions live in `src/main.cpp`. HTML import, export, and text-buffer conversion live in `src/document.*`. Word and phrase suggestions, local sentence completion, and SQLite-backed writing profiles live in `src/completion.*`, `src/sentence.*`, and `src/profiles.*`, respectively.

Bundled word frequencies and phrases live in `data/`. Edit the TSV inputs or regenerate phrases with `scripts/train_phrases.py`. CMake generates `word_data.hpp` from those inputs and `src/word_data.hpp.in`. Regression tests live in `tests/`, and `docs/Plan.md` tracks implementation milestones.

## Build, Test, and Development Commands

Install the Debian or Ubuntu build dependencies listed in `README.md`. The Linux CI workflow also installs `xvfb` and `xauth` for headless testing.

- `cmake -S . -B build -G Ninja` configures an out-of-source build.
- `cmake --build build` builds the editor and test executables.
- `./build/storyflow` launches the editor in a graphical session.
- `ctest --test-dir build --output-on-failure` runs the suite. Prefix it with `xvfb-run -a` on a headless machine, as Linux CI does.

## Coding Style & Naming Conventions

Use four-space indentation, braces on the same line as function definitions and control statements, `snake_case` for functions and variables, and `PascalCase` for types. Keep headers and implementations paired by module. Address compiler warnings from `-Wall -Wextra -Wpedantic`, enabled for the editor and completion library.

## Testing Guidelines

CTest runs standalone C++ executables named `<module>_test`. The registered tests are `document_roundtrip`, `word_completion`, and `writing_profiles`. Run a focused test with `ctest --test-dir build -R writing_profiles --output-on-failure`. Add regression cases to the relevant executable when changing behavior. The build defines no numeric coverage threshold.

## Commit & Pull Request Guidelines

Use short, imperative commit subjects that name the change. Recent commits use subjects like `Add writing profile changes to CMakeLists.txt`. In pull requests, describe the behavior change, report the tests run, link related issues when available, and include screenshots for visible editor changes.
