# Optional FUTO swipe worker (Linux)

`tabula-futo-swipe` runs the actual FUTO `SwipeEngine` with its ExecuTorch
XNNPACK backend, separately from GNOME Shell. It requires no network at runtime,
does not inject text, and keeps traces, context and candidates off diagnostic
streams. The extension package does not include the executable, models or
dictionary. Install them separately using trusted sources.

## Build and install

Requirements: Linux, Git, Bash, GNU Make, a C/C++17 toolchain, and Python 3
with `venv`. Tested with GCC 14.2 and CMake 4.2.3. For a fresh build, use a
dedicated scratch directory **outside** the Tabula worktree. Start in the
Tabula root and set `scratch` and `prefix` to absolute paths; `prefix` can
also be a scratch directory for a test install.

```sh
scratch="$HOME/tabula-swipe-build"
prefix="$HOME/.local"
futo="$scratch/futo-swipe-library"
mkdir -p "$scratch"
git clone https://gitlab.futo.org/keyboard/swipe-library.git "$futo"
git -C "$futo" checkout --detach e8ade0e03bc18e9609e1f56afbd4394049185a99
git -C "$futo" submodule update --init --recursive

# Match the benchmark's CMake compatibility fix for the host flatbuffers tool.
# The pinned Makefile also applies the XNNPACK exception and flatcc fixes.
et="$futo/third_party/executorch"
sed -i '/-DFLATBUFFERS_BUILD_TESTS=OFF/a\             -DCMAKE_POSITION_INDEPENDENT_CODE=ON' \
    "$et/third-party/CMakeLists.txt"

# Prepare the host code generators. The Makefile extracts torchgen from the
# PyTorch 2.10.0 CPU wheel and uses the union of ops.txt in its tracked models.
make -C "$futo" "$futo/.venv/bin/python3"
"$futo/.venv/bin/python3" -m pip install cmake==4.2.3 PyYAML==6.0.3 typing_extensions==4.15.0
make -C "$futo" third_party/executorch/cmake-out-host/libexecutorch.a

CMAKE="$futo/.venv/bin/cmake" bash native/swipe-build.sh "$futo" "$scratch/build" "$prefix"
```

The submodules pin ExecuTorch to `0b0e2c5cdd67c8b4396a46ea1d1aa72ffb0128d7`
and its nlohmann/json to `ac0133ea89a8fd730a9cc9649c5226a9995dc3e1`.
If the benchmark checkout and host archives are already prepared, skip the
clone and dependency build steps and point `futo` there. If those archives are
not at `third_party/executorch/cmake-out-host`, set `ET_BUILD` to their build
directory. Set `CMAKE` if your CMake executable is not on `PATH`. The script
stages the pinned FUTO sources and generated scoring header in `$scratch/build`,
leaving the original benchmark checkout, runner and instrumentation unchanged.
The installed executable is `$prefix/bin/tabula-futo-swipe`.

## Assets

Reuse the benchmark's `FUTO_ASSETS` directory if available. Otherwise fetch the
FP32 models and their metadata from
[FUTO swipe models](https://huggingface.co/futo-org/futo-swipe/tree/18328c3042b066952c0936b3771d492fe2ec289a)
at revision `18328c3042b066952c0936b3771d492fe2ec289a` and the US English
dictionary from AOSP LatinIME revision `127336e9f29d69607eab55982324b210279ae8c5`.
Keep the upstream notices alongside the assets and follow their licenses;
the worker source and build instructions do not grant redistribution rights
to those assets.

From the Tabula root, use an absolute asset path outside the extension:

```sh
data_dir="${XDG_DATA_HOME:-$HOME/.local/share}/tabula-futo"
assets="$data_dir/swipe"
model_url=https://huggingface.co/futo-org/futo-swipe/resolve/18328c3042b066952c0936b3771d492fe2ec289a
aosp_url=https://android.googlesource.com/platform/packages/inputmethods/LatinIME/+/127336e9f29d69607eab55982324b210279ae8c5
mkdir -p "$assets/models" "$assets/dict-src" "$assets/licenses"
for name in honorable_sturgeon magic_macaw hungry_jellyfish; do
    mkdir -p "$assets/models/$name"
    curl -fLSs "$model_url/$name/metadata.json" -o "$assets/models/$name/metadata.json"
done
for name in honorable_sturgeon magic_macaw; do
    curl -fLSs "$model_url/$name/model_fp32.pte" -o "$assets/models/$name/model_fp32.pte"
done
for file in context_lm.pte vocab.txt; do
    curl -fLSs "$model_url/hungry_jellyfish/$file" -o "$assets/models/hungry_jellyfish/$file"
done
curl -fLSs "$model_url/LICENSE.md" -o "$assets/models/FUTO-MODEL-LICENSE.md"
curl -fLSs "$aosp_url/NOTICE?format=TEXT" -o "$assets/licenses/AOSP-NOTICE.b64"
curl -fLSs "$aosp_url/dictionaries/en_US_wordlist.combined.gz?format=TEXT" \
    -o "$assets/dict-src/en_US_wordlist.combined.gz.b64"
(cd "$assets" && base64 -d dict-src/en_US_wordlist.combined.gz.b64 | gzip -d >en_US.combined)
checksums="$PWD/native/swipe-assets.sha256"
(cd "$assets" && sha256sum -c "$checksums")
```

Tabula looks for `$data_dir/tabula-futo-swipe` or `tabula-futo-swipe` on GNOME
Shell's `PATH`, and for the assets at `$data_dir/swipe`. Installing the worker
in the data dir works even if `$prefix/bin` is not on that `PATH`:

```sh
install -m 755 "$prefix/bin/tabula-futo-swipe" "$data_dir/tabula-futo-swipe"
```

Check startup without sending any user data:

```sh
"$prefix/bin/tabula-futo-swipe" "$assets" </dev/null
# {"event":"ready","version":1}
```

## Pipe protocol (version 1)

The executable takes exactly one argument, the asset directory. After loading
the dictionary and all three models it emits the `ready` object. Thereafter
each request and response is one flushed UTF-8 JSON line ending in LF. The
client correlates by a positive integer `id`.

- `points` has 1–2,048 `[x,y,t]` triples. Use the same normalized frame as
  the keys; excursions outside the keyboard are allowed (within `[-4,4]` on
  each axis). `t` is elapsed milliseconds, nondecreasing, up to 60,000.
- `keys` contains exactly one `{ch,x,y,w,h}` entry per lowercase ASCII `a`–`z`.
  `x` and `y` are normalized **centers** in `[0,1]`; `w` and `h` are full
  normalized dimensions in `(0,1]`. Entries can be in any order. The engine
  takes centers only and receives them in alphabetical slot order for the
  paired decoder. Changed centers update the actual layout, not the models.
- `context` is an array of up to 64 strings, each at most 256 UTF-8 bytes;
  pass `[]` to omit language-model reranking. One thread, beam width 100 and
  top-k 4 match the benchmark.
- Replies are `{"id":N,"words":[...]}` with up to four raw ranked candidates
  (each at most 256 UTF-8 bytes), or `{"id":N,"error":true}` for an invalid
  request with a valid ID or an exception in recognition. Truncated, malformed
  or overlong frames, and frames without an integer ID in `[1,2^64-1]`, close
  the pipe with a nonzero exit status. Frames are limited to 256 KiB before LF
  and JSON nesting is limited; stderr stays silent. Clean input EOF exits zero.

## Check benchmark parity

Use the existing `swipe-bench` directory, without regenerating or editing its
reference outputs. The verifier loads the recorded layout, rewrites timestamps
to elapsed milliseconds and compares the ordered raw candidates for all 1,946
traces in both modes, with the same 30 warm-up swipes per process.

```sh
python3 native/swipe-parity.py "$prefix/bin/tabula-futo-swipe" "$assets" /path/to/swipe-bench
```
