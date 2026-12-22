# obs-cancel-record-plugin

OBS Studio frontend plugin that adds an **X** button right after the Pause button in the recording controls. Clicking it cancels the current recording immediately: it stops the recording and deletes the file (discarded take).

## Behavior

- The **X** button appears only while a recording is active (same visibility window as Pause).
- Click **X** to stop and discard the current recording file.
- Normal **Stop** still saves the recording as usual.

This is meant for "bad take, redo it" workflows (e.g. reading a script on screen) without keeping throwaway files.

## Build

Requires OBS Studio dev headers/libs and Qt6 (Widgets). On this system these are provided by `obs-studio` and `qt6-base`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Produces `build/cancel-recording.so`.

## Install

Copy the module into your OBS user plugins directory:

```sh
mkdir -p ~/.config/obs-studio/plugins/cancel-recording/bin/64bit
cp target/cancel-recording.so ~/.config/obs-studio/plugins/cancel-recording/bin/64bit/
```

Then restart OBS Studio.

## Notes / caveats

- Discard is **permanent deletion** of the recording file (not recycle bin), same as the reference "delete last recording" approach.
- On Linux, clicking **X** kills OBS's `obs-ffmpeg-mux` child and force-stops the recording output, dropping buffered encoder data so no recording file is ever finalized or saved to disk.
- **Windows warning:** This Linux-only approach relies on `/proc` and POSIX signals, so the plugin does **not** delete recordings on Windows.
- The button is injected into the main controls dock by locating the built-in `pauseRecordButton`; if OBS changes that layout/object name, the plugin logs a warning and skips injection.
- Reference for the stop+delete flow: `delete_last_recording.lua` (OBS forum "Delete Last Recording" script).
