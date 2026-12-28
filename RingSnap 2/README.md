# Ring Snap: building it on your Mac

1. In Terminal, run `xcode-select --install` (Apple's compiler).
2. Install CMake from cmake.org, or with Homebrew: `brew install cmake`.
3. In Terminal, `cd` into this folder (type `cd `, drag the folder in, press Return).
4. Run these (the first one downloads JUCE, so you need internet):

       cmake -B build -DCMAKE_BUILD_TYPE=Release
       cmake --build build -j8

5. The VST3 and AU are copied into ~/Library/Audio/Plug-Ins automatically.
6. In Ableton 12: Settings > Plug-Ins, turn on VST3 system folders, then Rescan.

Snap: hold Shift while dragging the Frequency knob to step through notes.

Sidechain: choose "Sidechain" as the modulator, then pick the source track in the
sidechain section of the plug-in device in Live.

Presets are saved in ~/Library/Application Support/Ring Snap/Presets.
