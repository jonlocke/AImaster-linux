#include "wake_detector.h"

#include <dlfcn.h>
#include <jsoncpp/json/json.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <sys/stat.h>

namespace {
constexpr size_t kBlock = 800;          // 50 ms at 16 kHz
constexpr size_t kRingBlocks = 10;      // 0.5 s of audio before the gate opens
constexpr int kHangoverBlocks = 16;     // keep decoding 0.8 s after the level drops
constexpr double kMinOpenRms = 120.0;   // absolute floor for the gate
constexpr double kOpenFactor = 3.0;     // open when level > 3x noise floor

std::vector<std::string> split_words(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string w;
    while (in >> w) {
        std::transform(w.begin(), w.end(), w.begin(), [](unsigned char c) { return std::tolower(c); });
        out.push_back(w);
    }
    return out;
}

bool path_exists(const std::string& p) {
    struct stat st{};
    return ::stat(p.c_str(), &st) == 0;
}
}  // namespace

WakeDetector::~WakeDetector() {
    if (rec_ && rec_free_) rec_free_(rec_);
    if (model_ && model_free_) model_free_(model_);
    // libvosk stays mapped; unloading Kaldi at exit is not worth the risk.
}

double WakeDetector::rms(const int16_t* samples, size_t count) {
    if (count == 0) return 0.0;
    double acc = 0.0;
    for (size_t i = 0; i < count; ++i) acc += double(samples[i]) * double(samples[i]);
    return std::sqrt(acc / double(count));
}

bool WakeDetector::load(const std::string& library_path, const std::string& model_path,
                        const std::string& phrase, std::string& error) {
    phrase_words_ = split_words(phrase);
    if (phrase_words_.empty()) { error = "wake_phrase is empty"; return false; }
    if (!path_exists(library_path)) { error = "Vosk library not found at " + library_path; return false; }
    if (!path_exists(model_path + "/am/final.mdl") || !path_exists(model_path + "/conf")) {
        error = "Vosk model not found at " + model_path;
        return false;
    }
    lib_ = ::dlopen(library_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib_) { error = std::string("dlopen failed: ") + ::dlerror(); return false; }

    auto sym = [&](const char* name) { return ::dlsym(lib_, name); };
    model_new_ = reinterpret_cast<void* (*)(const char*)>(sym("vosk_model_new"));
    model_free_ = reinterpret_cast<void (*)(void*)>(sym("vosk_model_free"));
    rec_new_grm_ = reinterpret_cast<void* (*)(void*, float, const char*)>(sym("vosk_recognizer_new_grm"));
    rec_free_ = reinterpret_cast<void (*)(void*)>(sym("vosk_recognizer_free"));
    accept_ = reinterpret_cast<int (*)(void*, const char*, int)>(sym("vosk_recognizer_accept_waveform"));
    partial_ = reinterpret_cast<const char* (*)(void*)>(sym("vosk_recognizer_partial_result"));
    result_ = reinterpret_cast<const char* (*)(void*)>(sym("vosk_recognizer_result"));
    final_ = reinterpret_cast<const char* (*)(void*)>(sym("vosk_recognizer_final_result"));
    rec_reset_ = reinterpret_cast<void (*)(void*)>(sym("vosk_recognizer_reset"));
    set_words_ = reinterpret_cast<void (*)(void*, int)>(sym("vosk_recognizer_set_words"));
    auto set_log = reinterpret_cast<void (*)(int)>(sym("vosk_set_log_level"));
    if (!model_new_ || !model_free_ || !rec_new_grm_ || !rec_free_ || !accept_ || !partial_ ||
        !result_ || !final_ || !rec_reset_ || !set_words_) {
        error = "libvosk is missing expected symbols";
        return false;
    }
    if (set_log) set_log(-1);

    model_ = model_new_(model_path.c_str());
    if (!model_) { error = "vosk_model_new failed for " + model_path; return false; }

    std::string joined;
    for (size_t i = 0; i < phrase_words_.size(); ++i) joined += (i ? " " : "") + phrase_words_[i];
    Json::Value grammar(Json::arrayValue);
    grammar.append(joined);
    grammar.append("[unk]");
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    const std::string grammar_json = Json::writeString(wb, grammar);
    rec_ = rec_new_grm_(model_, 16000.0f, grammar_json.c_str());
    if (!rec_) { error = "vosk_recognizer_new_grm failed"; return false; }
    set_words_(rec_, 1);  // per-word confidences in final results
    return true;
}

void WakeDetector::reset() {
    pending_.clear();
    ring_.clear();
    gate_open_ = false;
    hangover_blocks_ = 0;
    utt_samples_ = 0;
    if (rec_) rec_reset_(rec_);
}

// Only final (end of utterance) results count, never partial guesses.
// The utterance must start with the full phrase as whole words ([unk] never
// matches), and every phrase word must reach the minimum confidence.
// "is it the same, Sam?" decodes as "[unk] hey sam" and must not fire.
bool WakeDetector::matches(const std::string& json) {
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string errs;
    std::istringstream in(json);
    if (!Json::parseFromStream(rb, in, &root, &errs)) return false;
    const std::string text = root.get("text", "").asString();
    if (text.empty()) return false;
    last_text_ = text;
    const auto words = split_words(text);
    if (words.size() < phrase_words_.size() ||
        !std::equal(phrase_words_.begin(), phrase_words_.end(), words.begin())) return false;
    double low = 1.0;
    const Json::Value& res = root["result"];
    for (Json::ArrayIndex i = 0; i < phrase_words_.size(); ++i) {
        if (!res.isArray() || i >= res.size()) { low = 0.0; break; }
        low = std::min(low, res[i].get("conf", 0.0).asDouble());
    }
    last_conf_ = low;
    if (res.isArray() && res.size() >= phrase_words_.size())
        last_phrase_end_s_ = res[Json::ArrayIndex(phrase_words_.size() - 1)].get("end", 0.0).asDouble();
    if (low < min_conf_) {
        std::ostringstream note;
        note << "rejected \"" << text << "\" (confidence " << int(low * 100) << "% < " << int(min_conf_ * 100) << "%)";
        reject_note_ = note.str();
        return false;
    }
    return true;
}

bool WakeDetector::decode(const int16_t* block, size_t count) {
    ++blocks_decoded_;
    utt_samples_ += count;
    fed_since_create_ += count;
    const int final_ready = accept_(rec_, reinterpret_cast<const char*>(block), int(count * sizeof(int16_t)));
    if (final_ready) return matches(result_(rec_));
    return false;
}

void WakeDetector::closeGate() {
    gate_open_ = false;
    last_utt_samples_ = utt_samples_;
    // Vosk word times keep counting across vosk_recognizer_reset (measured:
    // they are relative to all audio given to the recognizer since it was made).
    const unsigned long long fed = fed_since_create_;
    const unsigned long long end_samples = (unsigned long long)(last_phrase_end_s_ * 16000.0);
    last_after_phrase_ = end_samples < fed ? size_t(fed - end_samples) : 0;
    utt_samples_ = 0;
    rec_reset_(rec_);
}

bool WakeDetector::processBlock(const int16_t* block, size_t count) {
    ++blocks_total_;
    const double level = rms(block, count);
    last_rms_ = level;
    const double open_at = std::max(kMinOpenRms, noise_floor_ * kOpenFactor);

    if (!gate_open_) {
        // Track the room's noise floor only while nobody is talking.
        noise_floor_ = 0.97 * noise_floor_ + 0.03 * std::max(level, 1.0);
        ring_.emplace_back(block, block + count);
        if (ring_.size() > kRingBlocks) ring_.pop_front();
        if (level < open_at) return false;
        gate_open_ = true;
        ++gate_opens_;
        hangover_blocks_ = kHangoverBlocks;
        bool hit = false;
        for (const auto& b : ring_) {
            if (!hit) hit = decode(b.data(), b.size());
        }
        ring_.clear();
        if (hit) { closeGate(); return true; }
        return false;
    }

    if (level >= open_at * 0.66) hangover_blocks_ = kHangoverBlocks;
    else --hangover_blocks_;
    if (decode(block, count)) { closeGate(); return true; }
    if (hangover_blocks_ <= 0) {
        const bool hit = matches(final_(rec_));
        closeGate();
        return hit;
    }
    return false;
}

bool WakeDetector::feed(const int16_t* samples, size_t count) {
    if (!rec_) return false;
    bool hit = false;
    pending_.insert(pending_.end(), samples, samples + count);
    size_t off = 0;
    while (pending_.size() - off >= kBlock) {
        if (processBlock(pending_.data() + off, kBlock)) hit = true;
        off += kBlock;
        if (hit) break;
    }
    pending_.erase(pending_.begin(), pending_.begin() + long(off));
    if (hit) pending_.clear();
    return hit;
}
