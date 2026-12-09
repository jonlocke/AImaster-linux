// Feeds WAV files (16 kHz mono S16) through the same WakeDetector the service uses.
// Usage: wake_selftest <libvosk.so> <model_dir> "<phrase>" file.wav [file.wav ...]
#include "wake_detector.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <string>
#include <sys/resource.h>
#include <vector>

static double cpu_s() {
    timespec t{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char** argv) {
    if (argc < 5) { std::fprintf(stderr, "usage: %s lib model phrase wav...\n", argv[0]); return 2; }
    WakeDetector det;
    std::string err;
    const double c0 = cpu_s();
    if (!det.load(argv[1], argv[2], argv[3], err)) { std::printf("LOAD FAILED: %s\n", err.c_str()); return 1; }
    if (const char* mc = std::getenv("WAKE_MIN_CONF")) det.setMinConfidence(std::atof(mc));
    std::printf("load_cpu_s=%.2f\n", cpu_s() - c0);
    std::vector<int16_t> silence(16000 * 2, 0);
    for (int i = 4; i < argc; ++i) {
        std::ifstream in(argv[i], std::ios::binary);
        if (!in) { std::printf("%s: cannot open\n", argv[i]); continue; }
        std::vector<char> raw((std::istreambuf_iterator<char>(in)), {});
        if (raw.size() <= 44) continue;
        std::vector<int16_t> pcm((raw.size() - 44) / 2);
        std::copy(raw.begin() + 44, raw.begin() + 44 + long(pcm.size() * 2), reinterpret_cast<char*>(pcm.data()));
        det.reset();
        // Light noise floor first, then the clip, then silence so the gate closes.
        std::vector<int16_t> lead(16000, 0);
        for (size_t k = 0; k < lead.size(); ++k) lead[k] = int16_t((k * 7919) % 41) - 20;
        int hits = 0;
        const double t0 = cpu_s();
        for (auto* seg : {&lead, &pcm, &silence}) {
            for (size_t off = 0; off < seg->size(); off += 800) {
                const size_t n = std::min<size_t>(800, seg->size() - off);
                if (det.feed(seg->data() + off, n)) {
                    ++hits;
                    std::printf("  hit: conf=%.2f utterance_s=%.2f phrase_end_s=%.2f after_phrase_s=%.2f\n", det.lastConfidence(),
                                det.lastUtteranceSamples() / 16000.0, det.lastPhraseEndS(), det.lastSamplesAfterPhrase() / 16000.0);
                }
                const std::string note = det.takeRejectNote();
                if (!note.empty()) std::printf("  %s\n", note.c_str());
            }
        }
        const double audio_s = (lead.size() + pcm.size() + silence.size()) / 16000.0;
        std::printf("%s: hits=%d text=\"%s\" audio_s=%.1f cpu_s=%.2f\n", argv[i], hits, det.lastText().c_str(),
                    audio_s, cpu_s() - t0);
    }
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    std::printf("peak_rss_mb=%.1f\n", ru.ru_maxrss / 1024.0);
    return 0;
}
