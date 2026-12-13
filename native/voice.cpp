#include <transcribe.h>
#include <transcribe/asr4all.h>

#include <glib.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr int rate = 16000;
constexpr int batch_samples = rate / 10;
constexpr auto startup_limit = 8s;
constexpr auto recording_limit = 60s;
constexpr auto gap_limit = 3s;
constexpr auto stop_limit = 8s;
constexpr int sample_limit = rate * 60;
constexpr size_t command_limit = 256;
constexpr std::string_view ready_event = "{\"version\":1,\"event\":\"ready\"}\n";
constexpr std::string_view error_event = "{\"event\":\"error\"}\n";

bool nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

// The Shell supplies a private pipe. Each protocol line fits within PIPE_BUF
// so a nonblocking write either supplies the entire line or supplies nothing.
bool emit(int fd, std::string_view event) {
    const auto n = write(fd, event.data(), event.size());
    if (n == static_cast<ssize_t>(event.size())) return true;
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
    std::_Exit(1); // Closed transport; nothing left to notify.
}

std::string text_event(std::string_view event, const char *text, size_t bytes) {
    if (!text || bytes > PIPE_BUF || !g_utf8_validate(text, bytes, nullptr)) return {};
    std::string line = "{\"event\":\"";
    line += event;
    line += "\",\"text\":\"";
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char c : std::string_view(text, bytes)) {
        if (c == '"' || c == '\\') {
            line += '\\';
            line += c;
        } else if (c < 32) {
            line += "\\u00";
            line += hex[c >> 4];
            line += hex[c & 15];
        } else {
            line += c;
        }
    }
    line += "\"}\n";
    if (line.size() > PIPE_BUF) return {};
    return line;
}

struct Session {
    // Capture appends to a fixed buffer; acquire/release publishes only the
    // completed prefix. No sample already published is ever changed.
    std::vector<float> pcm = std::vector<float>(sample_limit);
    std::atomic<int> available{0};
    std::atomic<bool> loaded{false}, stopped{false};
    std::mutex events;
    std::string preview, final;
    bool finished = false;
};

std::string recognize(Session &shared, const char *path) {
    transcribe_model_load_params mp;
    transcribe_model_load_params_init(&mp);
    mp.backend = TRANSCRIBE_BACKEND_CPU;
    transcribe_model *raw_model = nullptr;
    if (transcribe_model_load_file(path, &mp, &raw_model) != TRANSCRIBE_OK) return {};
    std::unique_ptr<transcribe_model, decltype(&transcribe_model_free)>
        model(raw_model, transcribe_model_free);
    const char *arch = transcribe_model_arch_string(model.get());
    if (!arch || std::strcmp(arch, "asr4all") != 0) return {};

    transcribe_session_params sp;
    transcribe_session_params_init(&sp);
    sp.n_threads = 4;
    transcribe_session *raw_session = nullptr;
    if (transcribe_session_init(model.get(), &sp, &raw_session) != TRANSCRIBE_OK) return {};
    std::unique_ptr<transcribe_session, decltype(&transcribe_session_free)>
        session(raw_session, transcribe_session_free);

    transcribe_run_params run;
    transcribe_run_params_init(&run);
    run.language = "en";
    run.timestamps = TRANSCRIBE_TIMESTAMPS_NONE;
    transcribe_asr4all_stream_ext ext;
    transcribe_asr4all_stream_ext_init(&ext);
    ext.commit_frames = 16;
    ext.right_ctx_frames = 4;
    transcribe_stream_params stream;
    transcribe_stream_params_init(&stream);
    stream.family = &ext.ext;
    if (transcribe_stream_begin(session.get(), &run, &stream) != TRANSCRIBE_OK) return {};
    shared.loaded.store(true, std::memory_order_release);

    int fed = 0;
    std::string previous;
    for (;;) {
        const bool stopped = shared.stopped.load(std::memory_order_acquire);
        const int remaining = shared.available.load(std::memory_order_acquire) - fed;
        if (stopped && !remaining) break;
        if (!stopped && remaining < batch_samples) {
            std::this_thread::sleep_for(10ms);
            continue;
        }
        const int n = std::min(remaining, batch_samples);
        transcribe_stream_update update;
        transcribe_stream_update_init(&update);
        if (transcribe_stream_feed(session.get(), shared.pcm.data() + fed, n, &update) != TRANSCRIBE_OK)
            return {};
        fed += n;
        if (stopped || !update.result_changed) continue;
        transcribe_stream_text text;
        transcribe_stream_text_init(&text);
        if (transcribe_stream_get_text(session.get(), &text) != TRANSCRIBE_OK) return {};
        auto line = text_event("preview", text.full_text, text.full_text_bytes);
        if (!line.empty() && line != previous) {
            previous = line;
            std::lock_guard lock(shared.events);
            shared.preview = std::move(line);
        }
    }

    transcribe_stream_update update;
    transcribe_stream_update_init(&update);
    if (transcribe_stream_finalize(session.get(), &update) != TRANSCRIBE_OK || !update.is_final ||
        transcribe_stream_get_state(session.get()) != TRANSCRIBE_STREAM_FINISHED)
        return {};
    transcribe_stream_text text;
    transcribe_stream_text_init(&text);
    if (transcribe_stream_get_text(session.get(), &text) != TRANSCRIBE_OK) return {};
    // The pinned runtime can rewrite committed_text during finalize. Only
    // this complete full_text is authoritative; never reconstruct it.
    return text_event("final", text.full_text, text.full_text_bytes);
}

struct Capture {
    Session &shared;
    pw_main_loop *main = nullptr;
    pw_loop *loop = nullptr;
    pw_stream *stream = nullptr;
    bool failed = false, closing = false;
    Clock::time_point first_pcm{}, last_pcm{};

    ~Capture() { close(); }

    static void state(void *data, pw_stream_state old, pw_stream_state now, const char *) {
        auto &self = *static_cast<Capture *>(data);
        if (self.closing) return;
        if (now == PW_STREAM_STATE_ERROR ||
            (now == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED))
            self.failed = true;
    }

    static void process(void *data) {
        auto &self = *static_cast<Capture *>(data);
        auto *buffer = pw_stream_dequeue_buffer(self.stream);
        if (!buffer) return;
        if (buffer->buffer->n_datas == 1) self.append(buffer->buffer->datas[0]);
        pw_stream_queue_buffer(self.stream, buffer);
    }

    void append(const spa_data &data) {
        if (!data.chunk || !data.data || data.maxsize < sizeof(float)) return;
        const auto &chunk = *data.chunk;
        if (chunk.flags & SPA_CHUNK_FLAG_CORRUPTED) return;
        if (chunk.stride != 0 && chunk.stride != sizeof(float)) {
            failed = true;
            return;
        }
        auto offset = chunk.offset % data.maxsize;
        auto bytes = std::min(chunk.size, data.maxsize);
        if (offset % sizeof(float) || bytes % sizeof(float) || data.maxsize % sizeof(float)) {
            failed = true;
            return;
        }
        const int used = shared.available.load(std::memory_order_relaxed);
        const int n = std::min<int>(sample_limit - used, bytes / sizeof(float));
        if (!n) return;
        const auto *source = static_cast<const char *>(data.data);
        for (int i = 0; i < n; ++i) {
            float sample = 0;
            if (!(chunk.flags & SPA_CHUNK_FLAG_EMPTY))
                std::memcpy(&sample, source + offset, sizeof(sample));
            shared.pcm[used + i] = std::isfinite(sample) ? std::clamp(sample, -1.f, 1.f) : 0.f;
            offset += sizeof(sample);
            if (offset == data.maxsize) offset = 0;
        }
        last_pcm = Clock::now();
        if (!used) first_pcm = last_pcm;
        shared.available.store(used + n, std::memory_order_release);
    }

    bool start() {
        pw_init(nullptr, nullptr);
        main = pw_main_loop_new(nullptr);
        if (!main) return false;
        loop = pw_main_loop_get_loop(main);
        pw_loop_enter(loop);
        static const pw_stream_events events = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.state_changed = state;
            e.process = process;
            return e;
        }();
        auto *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                                        PW_KEY_MEDIA_ROLE, "Communication", PW_KEY_NODE_NAME,
                                        "tabula-futo-voice", PW_KEY_NODE_DESCRIPTION,
                                        "Tabula dictation microphone", nullptr);
        if (!props) return false;
        stream = pw_stream_new_simple(loop, "Tabula dictation", props, &events, this);
        if (!stream) return false;
        uint8_t buf[512];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        spa_audio_info_raw format{};
        format.format = SPA_AUDIO_FORMAT_F32;
        format.rate = rate;
        format.channels = 1;
        format.position[0] = SPA_AUDIO_CHANNEL_MONO;
        const spa_pod *param = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &format);
        // No RT_PROCESS flag: callbacks execute on this main loop.
        return pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                                 static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                                              PW_STREAM_FLAG_MAP_BUFFERS),
                                 &param, 1) == 0;
    }

    void close() {
        closing = true;
        if (stream) {
            pw_stream_destroy(stream);
            stream = nullptr;
        }
        if (main) {
            pw_loop_leave(loop);
            pw_main_loop_destroy(main);
            main = nullptr;
            loop = nullptr;
        }
    }
};

// Exact command grammar: allow JSON whitespace at token boundaries, not
// within strings, extra fields, or escaped aliases for the protocol tokens.
bool is_stop(std::string_view line) {
    for (std::string_view token : {"{", "\"op\"", ":", "\"stop\"", "}"}) {
        auto i = line.find_first_not_of(" \t\r");
        if (i == line.npos || line.substr(i, token.size()) != token) return false;
        line.remove_prefix(i + token.size());
    }
    return line.find_first_not_of(" \t\r") == line.npos;
}

int run_worker(int out, const char *path) {
    auto owner = std::make_shared<Session>();
    auto &shared = *owner;
    Capture capture{shared};
    const auto start = Clock::now();
    auto stop_time = start;
    const auto fail = [&]() -> int {
        alarm(2); // Bound even a stuck PipeWire teardown.
        capture.close();
        const auto deadline = Clock::now() + 250ms;
        while (!emit(out, error_event) && Clock::now() < deadline)
            std::this_thread::sleep_for(10ms);
        return 1;
    };
    if (!capture.start()) return fail();
    // The supervisor can exit even if an upstream load/inference call is
    // blocked. Nothing outlives this process, including the capture stream.
    std::thread engine([owner, path] {
        std::string result;
        try { result = recognize(*owner, path); } catch (...) {}
        std::lock_guard lock(owner->events);
        owner->final = std::move(result);
        owner->finished = true;
    });
    engine.detach();

    bool ready = false;
    bool stopped = false;
    std::string command;
    for (;;) {
        pollfd fds[] = {{STDIN_FILENO, POLLIN, 0},
                        {capture.loop ? pw_loop_get_fd(capture.loop) : -1, POLLIN, 0}};
        if (poll(fds, 2, 20) < 0) {
            if (errno == EINTR) continue;
            return fail();
        }
        if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) std::_Exit(0);
        if (fds[0].revents & POLLIN) {
            char bytes[command_limit];
            const auto n = read(STDIN_FILENO, bytes, sizeof(bytes));
            if (!n) std::_Exit(0);
            if (n < 0 && errno != EAGAIN && errno != EINTR) return fail();
            for (ssize_t i = 0; i < n; ++i) {
                if (bytes[i] == '\n') {
                    if (stopped || !is_stop(command) || capture.failed || !shared.available.load())
                        return fail();
                    stopped = true;
                    stop_time = Clock::now();
                    alarm(10); // Backstop for an unexpectedly stuck local teardown.
                    capture.close();
                    shared.stopped.store(true, std::memory_order_release);
                    command.clear();
                } else if (command.size() == command_limit) {
                    return fail();
                } else {
                    command += bytes[i];
                }
            }
        }
        if (capture.loop && fds[1].revents) {
            const auto result = pw_loop_iterate(capture.loop, 0);
            if (result < 0 && result != -EINTR) return fail();
        }
        const auto now = Clock::now();
        if (capture.failed || (!ready && now - start >= startup_limit) ||
            (stopped && now - stop_time >= stop_limit) ||
            (!stopped && capture.first_pcm != Clock::time_point{} &&
             (now - capture.first_pcm >= recording_limit || now - capture.last_pcm >= gap_limit ||
              shared.available.load(std::memory_order_relaxed) == sample_limit)))
            return fail();

        bool finished;
        std::string event;
        {
            std::lock_guard lock(shared.events);
            finished = shared.finished;
            if (finished) event = shared.final;
            else if (!stopped && ready) event.swap(shared.preview);
        }
        if (finished && event.empty()) return fail();
        if (!ready && capture.first_pcm != Clock::time_point{} &&
            shared.loaded.load(std::memory_order_acquire)) {
            ready = emit(out, ready_event);
            if (ready && !stopped) alarm(70);
        }
        if (ready && !event.empty() && emit(out, event) && finished) std::_Exit(0);
    }
}
} // namespace

int main(int argc, char **argv) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGALRM, SIG_DFL);
    alarm(10); // Startup backstop, including before the polling loop begins.
    const int out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (out < 0 || !nonblocking(out)) return 1;
    // Libraries can log directly, not just through their log callbacks.
    // Keep their stdout/stderr and any core dumps off the protocol and disk.
    const int sink = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (sink < 0 || dup2(sink, STDOUT_FILENO) < 0 || dup2(sink, STDERR_FILENO) < 0 ||
        prctl(PR_SET_DUMPABLE, 0) < 0 || argc != 2 || !nonblocking(STDIN_FILENO)) {
        emit(out, error_event);
        return 1;
    }
    close(sink);
    try {
        std::_Exit(run_worker(out, argv[1]));
    } catch (...) {
        emit(out, error_event);
        std::_Exit(1);
    }
}
