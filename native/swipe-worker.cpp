// SPDX-License-Identifier: GPL-3.0-or-later
#include "swipe_decoder/engine.hpp"
#include "swipe_decoder/trie.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace {
using nlohmann::json;
using namespace swipe_decoder;

constexpr size_t max_line = 256 * 1024;
constexpr size_t max_points = 2048;
constexpr size_t max_word_bytes = 256;
constexpr int max_candidates = 4;
constexpr char letters[] = "abcdefghijklmnopqrstuvwxyz";
constexpr size_t key_count = sizeof(letters) - 1;

// Upstream can write diagnostics directly to the standard fds. Keep the
// protocol pipe separate and discard those logs, even on inference errors.
struct CloseFile {
    void operator()(FILE* file) const { std::fclose(file); }
};
using Pipe = std::unique_ptr<FILE, CloseFile>;
Pipe open_protocol_output() {
    const int fd = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    Pipe out(fd == -1 ? nullptr : fdopen(fd, "w"));
    if (!out) {
        if (fd != -1) close(fd);
        return out;
    }
    const int sink = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (sink == -1) return {};
    const bool redirected = dup2(sink, STDOUT_FILENO) != -1 &&
                            dup2(sink, STDERR_FILENO) != -1;
    close(sink);
    if (!redirected) out.reset();
    return out;
}

bool send(FILE* out, const json& message) {
    const auto bytes = message.dump();
    return std::fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size() &&
           std::fputc('\n', out) != EOF && std::fflush(out) == 0;
}

void require(bool valid) {
    if (!valid) throw std::runtime_error("invalid swipe request");
}

double number_in(const json& value, double low, double high) {
    require(value.is_number());
    const auto n = value.get<double>();
    require(std::isfinite(n) && n >= low && n <= high);
    return n;
}

KeyboardLayout layout_for(const json& keys) {
    require(keys.is_array() && keys.size() == key_count);
    std::array<float, key_count> cx{}, cy{};
    std::array<bool, key_count> seen{};
    for (const auto& key : keys) {
        const auto& ch = key.at("ch").get_ref<const std::string&>();
        require(ch.size() == 1 && ch[0] >= 'a' && ch[0] <= 'z');
        const size_t i = ch[0] - 'a';
        require(!seen[i]);
        seen[i] = true;
        cx[i] = number_in(key.at("x"), 0, 1);
        cy[i] = number_in(key.at("y"), 0, 1);
        // The local decoder uses key sizes. Upstream takes centers only.
        require(number_in(key.at("w"), 0, 1) > 0 && number_in(key.at("h"), 0, 1) > 0);
    }
    return make_layout(letters, cx.data(), cy.data(), key_count);
}

json recognize(SwipeEngine& engine, const json& request) {
    const auto& points = request.at("points");
    require(points.is_array() && !points.empty() && points.size() <= max_points);
    SwipeSegOwned trace;
    double previous_t = 0;
    for (const auto& point : points) {
        require(point.is_array() && point.size() == 3);
        // Preserve excursions beyond the keyboard; the engine resamples
        // before clamping. Bound elapsed time before its 60 Hz allocation.
        trace.x.push_back(number_in(point[0], -4, 4));
        trace.y.push_back(number_in(point[1], -4, 4));
        previous_t = number_in(point[2], previous_t, 60000);
        trace.t.push_back(previous_t);
    }

    const auto& context = request.at("context");
    require(context.is_array() && context.size() <= 64);
    std::vector<std::string> context_words;
    for (const auto& item : context) {
        const auto& word = item.get_ref<const std::string&>();
        require(word.size() <= max_word_bytes);
        context_words.push_back(word);
    }

    SwipeEngine::Mode mode;
    mode.layout = layout_for(request.at("keys"));
    require(engine.setMode(mode));
    const auto candidates = engine.recognize(trace.x.data(), trace.y.data(), trace.t.data(),
                                             trace.x.size(), context_words);
    auto words = json::array();
    for (const auto& candidate : candidates) {
        if (words.size() == max_candidates) break;
        require(candidate.word.size() <= max_word_bytes);
        words.push_back(candidate.word);
    }
    return words;
}

int run(FILE* out, const std::filesystem::path& assets) {
    auto dictionary = load_trie_simple((assets / "en_US.combined").string());
    if (!dictionary || dictionary->size() == 0) return 1;

    const auto models = assets / "models";
    SwipeEngine::Config config;
    config.encoder_path = (models / "honorable_sturgeon/model_fp32.pte").string();
    config.decoder_path = (models / "magic_macaw/model_fp32.pte").string();
    config.lm_model_path = (models / "hungry_jellyfish/context_lm.pte").string();
    config.lm_vocab_path = (models / "hungry_jellyfish/vocab.txt").string();
    config.layout = default_en_qwerty();  // Replaced with actual geometry on each request.
    config.dictionaries = {dictionary->itrie()};
    config.num_threads = 1;
    config.beam_width = 100;
    config.top_k = max_candidates;

    SwipeEngine engine;
    if (!engine.init(config) || !engine.hasDecoder() || !engine.hasLm()) return 1;
    if (!send(out, {{"version", 1}, {"event", "ready"}})) return 1;

    std::string line;
    for (;;) {
        const int c = std::getchar();
        if (c == EOF) return line.empty() && !std::ferror(stdin) ? 0 : 1;
        if (c != '\n') {
            if (line.size() == max_line || c == '\0') return 1;
            line.push_back(static_cast<char>(c));
            continue;
        }

        const auto request = json::parse(line, [](int depth, json::parse_event_t, json&) {
            require(depth <= 8);
            return true;
        });
        line.clear();
        const auto& id = request.at("id");
        if (!id.is_number_unsigned() || id.get<std::uint64_t>() == 0) return 1;

        try {
            if (!send(out, {{"id", id}, {"words", recognize(engine, request)}})) return 1;
        } catch (const std::exception&) {
            if (!send(out, {{"id", id}, {"error", true}})) return 1;
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 2 || argv[1][0] == '\0') return 1;
    auto out = open_protocol_output();
    if (!out) return 1;
    try {
        return run(out.get(), argv[1]);
    } catch (const std::exception&) {
        // Parse/framing failure without a trustworthy id: close the pipe.
        return 1;
    }
}
