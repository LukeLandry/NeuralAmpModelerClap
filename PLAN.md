# NeuralAmpModeler CLAP Wrapper Plan

## Goal

Create a minimal CLAP audio-effect plugin wrapper around `NeuralAmpModelerCore` with a required model-selection GUI. The plugin should load `.nam` model files, process audio through the active model, persist the selected model path in CLAP state, and avoid extra controls such as bypass, level, or gate.

## Scope

- CLAP audio effect plugin.
- Minimal embedded GUI for selecting a `.nam` model file.
- No plugin parameters for bypass, levels, gate, or tone controls.
- Passthrough audio when no model is loaded or loading fails.
- Asynchronous/non-audio-thread model loading.
- State save/restore of the selected model path.
- Linux X11 GUI support first; Windows/macOS GUI hooks can be added later.

## TODO

1. Project Setup
   - Create a CMake C++20 project.
   - Fetch CLAP headers from `free-audio/clap`.
   - Fetch `NeuralAmpModelerCore` from `LukeLandry/NeuralAmpModelerCore`.
   - Build a `.clap` shared module target.

2. NAM Core Integration
   - Compile the required NAM core source files into a static/object target.
   - Include Eigen and bundled NAM dependencies.
   - Compile NAM with `NAM_SAMPLE_FLOAT` for direct CLAP float audio processing.
   - Apply Eigen alignment safety definitions if needed.

3. CLAP Plugin Core
   - Implement CLAP entry point, descriptor, and plugin factory.
   - Implement plugin lifecycle callbacks.
   - Implement stereo audio input/output ports.
   - Implement CLAP state extension for the selected model path.
   - Process through NAM when loaded; otherwise passthrough.

4. Model Loading
   - Add a model-loader component using `nam::get_dsp(path)`.
   - Ensure loading and reset/prewarm work never run in the audio callback.
   - Publish loaded DSP instances safely to the audio thread.
   - Report loading errors to the GUI status text.

5. Minimal GUI
   - Implement CLAP GUI extension.
   - Provide an embedded X11 child window for Linux.
   - Add a `Load Model...` control.
   - Open a native file picker for `.nam` files.
   - Display the active model path and load status.

6. Documentation And Verification
   - Add README build and install notes.
   - Document the current Linux/X11-first GUI limitation.
   - Configure and build the project.
   - Run `clap-validator` if available.

## Commit Strategy

Commit after each completed step:

1. Add plan document.
2. Add project/dependency build skeleton.
3. Add CLAP plugin core and NAM processing wrapper.
4. Add minimal GUI and file selection.
5. Add docs and verification fixes.
