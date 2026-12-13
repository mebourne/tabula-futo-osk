# Optional FUTO dictation helper (Linux / PipeWire)

`tabula-futo-voice` is an independent, on-demand, English-only helper. It uses CPU inference and the default PipeWire microphone. A normal desktop PipeWire session and its session manager (e.g. WirePlumber) must already be running, and the session must allow microphone capture. The helper needs no root privileges, `pw-record`, or child process. Killing the helper closes its own PipeWire connection even if the model load or inference is blocked.

## Build the pinned runtime

Use a C++17 compiler, Git, CMake, and pkg-config. Development packages: Fedora `gcc-c++ cmake pkgconf-pkg-config pipewire-devel glib2-devel`; Debian `build-essential cmake pkg-config libpipewire-0.3-dev libglib2.0-dev`. Build on the machine that will run the helper: the pinned runtime uses host-native CPU optimizations. The tested orb used CMake 4.5.1 (`uvx --from cmake==4.5.1 cmake`), GCC 14, and PipeWire 1.4.2.

From the Tabula checkout root, set `repo="$PWD"`, and set `work` and `prefix` to absolute paths outside the checkout. For a local desktop install, `prefix="$HOME/.local"`; for an orb test, use a scratch `prefix` under `work`. If reusing the installed/runtime build from voice validation, skip this block and set `build` to that `voice-validation/build` directory instead. The build must be of the pinned revision, not just any installation reporting version `0.2.0`.

```sh
mkdir -p "$work"
pin=2763a3e277ce18aba356ea6cefd6deb5e2bd0de8
git clone https://gitlab.futo.org/keyboard/transcribe.cpp.git "$work/transcribe.cpp"
git -C "$work/transcribe.cpp" checkout --detach "$pin"
test "$(git -C "$work/transcribe.cpp" rev-parse HEAD)" = "$pin"
build="$work/transcribe-build"
cmake -S "$work/transcribe.cpp" -B "$build" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib \
  -DTRANSCRIBE_BUILD_SHARED=ON -DTRANSCRIBE_INSTALL=ON \
  -DTRANSCRIBE_BUILD_TESTS=OFF -DTRANSCRIBE_BUILD_EXAMPLES=OFF \
  -DTRANSCRIBE_METAL=OFF -DTRANSCRIBE_VULKAN=OFF \
  -DTRANSCRIBE_CUDA=OFF -DTRANSCRIBE_HIP=OFF \
  -DTRANSCRIBE_USE_SYSTEM_BLAS=OFF -DTRANSCRIBE_USE_OPENMP=OFF
cmake --build "$build" --target transcribe -j 4
```

This is the `transcribe.cpp` submodule pin of FUTO Voice Input app revision `cfdd40985f7a5312fcf3f9e65f9c990391c8f3d1`. The engine is MIT-licensed, separately from the model.

## Build and install the helper

```sh
runtime="$prefix/lib/tabula-futo-voice"
mkdir -p "$work" "$prefix/bin"
cmake --install "$build" --prefix "$runtime"
c++ -O2 -std=c++17 -Wall -Wextra -Werror -pthread "$repo/native/voice.cpp" \
  -I"$runtime/include" $(pkg-config --cflags libpipewire-0.3 glib-2.0) \
  -L"$runtime/lib" -ltranscribe $(pkg-config --libs libpipewire-0.3 glib-2.0) \
  '-Wl,-rpath,$ORIGIN/../lib/tabula-futo-voice/lib' -o "$work/tabula-futo-voice"
install -m 755 "$work/tabula-futo-voice" "$prefix/bin/tabula-futo-voice"
ldd "$prefix/bin/tabula-futo-voice"
data="${XDG_DATA_HOME:-$HOME/.local/share}/tabula-futo"
mkdir -p "$data"
```

Keep the installed executable and its private runtime layout together. For Tabula, the executable must be on GNOME Shell's `PATH` or installed as `${XDG_DATA_HOME:-$HOME/.local/share}/tabula-futo/tabula-futo-voice`. If Shell's `PATH` does not include the install directory, use a symlink rather than copying the executable away from its relative runtime:

```sh
ln -s "$prefix/bin/tabula-futo-voice" "$data/tabula-futo-voice"
```

Supply the default English `asr4all-m-gptq-Q8_0.gguf` separately. The app's [model URL](https://dl.voiceinput.futo.org/VoiceInput/asr4all-m-gptq-Q8_0.gguf) and expected SHA-256 are bound by its build configuration:

```sh
# Set model to the path of the separately supplied GGUF.
printf '%s  %s\n' 5791f76d0f010885f36aa4b93e1d560fef0c8416004c97a843e9c5d640a036d0 "$model" |
  sha256sum -c - && install -m 644 "$model" "$data/asr4all-m-gptq-Q8_0.gguf"
```

Do not bundle or redistribute the GGUF. The licensing and source-conversion provenance of this exact blob are not established by the engine's MIT license or by the app's checksum.

## Private pipe protocol

Spawn `tabula-futo-voice /absolute/path/to/asr4all-m-gptq-Q8_0.gguf` with private stdin/stdout pipes. Each worker handles one session:

- Capture begins on invocation, concurrently with model load. `{"version":1,"event":"ready"}` means the model is ready **and** the microphone supplied PCM.
- `{"event":"preview","text":"…"}` is an optional whole hypothesis, never an append-only prefix or text to insert. Intermediate previews may be skipped; the producer does not block capture for a slow reader.
- Send `{"op":"stop"}` plus a newline and **keep stdin open** while awaiting the result. Capture closes immediately, then the worker drains pending samples and finalizes. The one `{"event":"final","text":"…"}` uses the runtime's complete final `full_text` unchanged. Silence yields `"text":""`. The worker exits successfully after the line. This avoids the pinned runtime's known rewrite of `committed_text` at finalization.
- `{"event":"error"}` is a generic failure; an unexpected exit/EOF without a terminal event is also a failure. To cancel, close stdin or kill the worker and reap it. A cancelled session must not commit any buffered result.
- Command lines are at most 256 bytes before the newline. Output lines are at most Linux `PIPE_BUF` (4096 bytes), including the newline. A final that cannot fit is an error, never a truncated transcript.
- The helper bounds startup at 8 s, audio at 60 s (or 960,000 samples), PCM gaps after first audio at 3 s, and finalization at 8 s after Stop, with process-level backstops for stuck native calls. Reaching a recording limit without Stop is an error, not automatic insertion. Audio is 16 kHz mono float, held only in process memory. There are no recording files or network requests; stdout is the private protocol, not a log.
