#pragma once
// Wake word detector: energy gate in front of a Vosk keyword grammar.
// Vosk (libvosk.so) is loaded with dlopen so a missing library or model
// only disables wake mode; it never stops AImaster from starting.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

class WakeDetector {
public:
    WakeDetector() = default;
    ~WakeDetector();
    WakeDetector(const WakeDetector&) = delete;
    WakeDetector& operator=(const WakeDetector&) = delete;

    // Loads libvosk and the model. Returns false (with error) on any failure.
    bool load(const std::string& library_path, const std::string& model_path,
              const std::string& phrase, std::string& error);
    // Minimum Vosk word confidence for every phrase word (0..1).
    void setMinConfidence(double c) { min_conf_ = c; }
    bool loaded() const { return rec_ != nullptr; }

    // Feed 16 kHz mono S16 audio. Returns true when the full phrase is heard.
    bool feed(const int16_t* samples, size_t count);
    // Drop all buffered state (used while muted and after a detection).
    void reset();

    double noiseFloor() const { return noise_floor_; }
    double lastRms() const { return last_rms_; }
    unsigned long gateOpens() const { return gate_opens_; }
    unsigned long blocksDecoded() const { return blocks_decoded_; }
    unsigned long blocksTotal() const { return blocks_total_; }
    const std::string& lastText() const { return last_text_; }
    double lastConfidence() const { return last_conf_; }   // lowest phrase-word confidence
    // Samples in the utterance that produced the last detection (gate open to hit).
    size_t lastUtteranceSamples() const { return last_utt_samples_; }
    // Audio (in samples) heard after the wake phrase ended, up to the detection.
    size_t lastSamplesAfterPhrase() const { return last_after_phrase_; }
    double lastPhraseEndS() const { return last_phrase_end_s_; }
    std::string takeRejectNote() { std::string s; s.swap(reject_note_); return s; }

    static double rms(const int16_t* samples, size_t count);

private:
    bool processBlock(const int16_t* block, size_t count);
    bool decode(const int16_t* block, size_t count);
    bool matches(const std::string& json);
    void closeGate();

    void* lib_ = nullptr;
    void* model_ = nullptr;
    void* rec_ = nullptr;
    std::vector<std::string> phrase_words_;

    // dlsym'd Vosk C API
    void* (*model_new_)(const char*) = nullptr;
    void (*model_free_)(void*) = nullptr;
    void* (*rec_new_grm_)(void*, float, const char*) = nullptr;
    void (*rec_free_)(void*) = nullptr;
    int (*accept_)(void*, const char*, int) = nullptr;
    const char* (*partial_)(void*) = nullptr;
    const char* (*result_)(void*) = nullptr;
    const char* (*final_)(void*) = nullptr;
    void (*rec_reset_)(void*) = nullptr;
    void (*set_words_)(void*, int) = nullptr;

    std::vector<int16_t> pending_;            // partial block carry-over
    std::deque<std::vector<int16_t>> ring_;   // pre-gate audio (~0.5 s)
    bool gate_open_ = false;
    int hangover_blocks_ = 0;
    size_t utt_samples_ = 0;
    size_t last_utt_samples_ = 0;
    unsigned long long fed_since_create_ = 0;   // samples given to Vosk since the recognizer was made
    double last_phrase_end_s_ = 0.0;
    size_t last_after_phrase_ = 0;
    double min_conf_ = 0.85;
    double last_conf_ = 0.0;
    std::string reject_note_;
    double noise_floor_ = 150.0;
    double last_rms_ = 0.0;
    unsigned long gate_opens_ = 0;
    unsigned long blocks_decoded_ = 0;
    unsigned long blocks_total_ = 0;
    std::string last_text_;
};
