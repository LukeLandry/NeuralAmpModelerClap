# NeuralAmpModelerClap

Minimal CLAP audio-effect wrapper for NeuralAmpModelerCore. It loads `.nam` models, stores the selected model path in CLAP state, and passes audio through when no model is loaded.

## Dependencies

- CMake 3.24 or newer
- C++20 compiler
- Git, for CMake `FetchContent` dependencies
- POSIX threads
- Linux: X11 development files for the embedded GUI (`libx11-dev` or distro equivalent)
- Optional runtime file picker: `zenity` or `kdialog`
- Optional validation: `clap-validator`

CMake fetches CLAP headers from `free-audio/clap` and NAM core from `LukeLandry/NeuralAmpModelerCore`.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The plugin is written to `build/NeuralAmpModelerClap.clap`.

## Install

Install manually by copying the built CLAP module into a CLAP plugin directory, for example:

```sh
mkdir -p ~/.clap
cp build/NeuralAmpModelerClap.clap ~/.clap/
```

Restart or rescan plugins in the host after installing.

## Run

Load `NeuralAmpModelerClap` in a CLAP host, open the plugin GUI, and click `Load Model...` to select a `.nam` model. Audio passes through until a model is loaded successfully.

The runtime file picker uses `zenity` first, then `kdialog`. If neither is installed, the load button cannot open a file picker.

## Current Limitations

- The embedded GUI is Linux X11-only. Builds without X11 support expose no GUI.
- Windows, macOS, Wayland-native GUI support, and bundled plugin packaging are not implemented yet.

## Validation

After building, validate the CLAP module if `clap-validator` is installed:

```sh
clap-validator validate build/NeuralAmpModelerClap.clap
```

Also test in a CLAP host by confirming that the plugin scans, opens its X11 GUI on Linux, loads a `.nam` file through `zenity` or `kdialog`, persists the model path across save/load, and processes audio without underruns.
