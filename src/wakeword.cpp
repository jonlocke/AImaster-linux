#include "wakeword.h"

#include "config_loader.h"
#include "linux_integrations.hpp"
#include "tts.hpp"
#include "wake_detector.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

constexpr int kRate = 16000;
constexpr size_t kPrerollMax = kRate * 10;      // keep up to 10 s (whole wake utterance)
constexpr int kCooldownMs = 1500;           // after TTS / recording / STT

AppConfig* g_cfg = nullptr;
WakeNotify g_notify;
std::thread g_thread;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_armed{false};
std::atomic<int> g_available{0};  // 0 loading, 1 ready, -1 failed
std::atomic<bool> g_enabled{false};

// Capture process state. Lock order: mic service mutex -> g_cap_mutex, never the reverse.
std::mutex g_cap_mutex;
pid_t g_cap_pid = -1;
int g_cap_fd = -1;
std::atomic<unsigned> g_claim_gen{0};

void log_line(const std::string& s) {
    std::fprintf(stderr, "[Wake] %s\n", s.c_str());
    std::fflush(stderr);
}

// Screen output (serial in INT mode, which can be slow) plus a journal line.
void notify(const std::string& msg, bool recording) {
    std::fprintf(stderr, "%s\n", msg.c_str());
    std::fflush(stderr);
    if (g_notify) g_notify(msg, recording);
}

void kill_capture_locked() {
    if (g_cap_pid > 0) {
        ::kill(g_cap_pid, SIGTERM);
        int st = 0;
        ::waitpid(g_cap_pid, &st, 0);
        g_cap_pid = -1;
    }
}

// Called from the wake thread only.
void close_capture() {
    std::lock_guard<std::mutex> lock(g_cap_mutex);
    kill_capture_locked();
    if (g_cap_fd >= 0) { ::close(g_cap_fd); g_cap_fd = -1; }
}

bool start_capture(unsigned gen_seen) {
    std::lock_guard<std::mutex> lock(g_cap_mutex);
    if (g_claim_gen.load() != gen_seen) return false;  // someone claimed the mic meanwhile
    if (g_cap_pid > 0) return true;
    int fds[2];
    if (::pipe(fds) != 0) return false;
    const std::string device = g_cfg->mic_record_device;
    pid_t pid = ::fork();
    if (pid < 0) { ::close(fds[0]); ::close(fds[1]); return false; }
    if (pid == 0) {
        ::dup2(fds[1], STDOUT_FILENO);
        const int null_fd = ::open("/dev/null", O_WRONLY);
        if (null_fd >= 0) ::dup2(null_fd, STDERR_FILENO);
        ::close(fds[0]);
        ::close(fds[1]);
        std::vector<std::string> args = {"arecord", "-q", "-t", "raw", "-f", "S16_LE", "-r", "16000", "-c", "1"};
        if (!device.empty()) { args.push_back("-D"); args.push_back(device); }
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    ::close(fds[1]);
    g_cap_pid = pid;
    g_cap_fd = fds[0];
    return true;
}

long long ms_since(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

// Watch the WAV that the normal recorder writes and stop on trailing silence.
void endpoint_recording(double noise_floor) {
    const int silence_ms = std::max(300, g_cfg->wake_silence_ms);
    const int cap_ms = std::max(3, g_cfg->wake_max_record_s) * 1000;
    const double threshold = std::max(100.0, noise_floor * 2.5);
    const auto started = Clock::now();
    const std::string path = micRecordingPath();
    std::streamoff offset = 44;  // arecord's WAV header
    bool heard_speech = false;
    int silent_ms = 0;
    std::vector<int16_t> buf;
    while (!g_stop.load() && micRecordingActive()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::ifstream in(path, std::ios::binary);
        if (in) {
            in.seekg(0, std::ios::end);
            const std::streamoff size = in.tellg();
            while (size - offset >= 3200) {  // 100 ms blocks
                buf.assign(1600, 0);
                in.seekg(offset);
                in.read(reinterpret_cast<char*>(buf.data()), 3200);
                if (in.gcount() != 3200) break;
                offset += 3200;
                if (WakeDetector::rms(buf.data(), buf.size()) >= threshold) { heard_speech = true; silent_ms = 0; }
                else silent_ms += 100;
            }
        }
        const long long elapsed = ms_since(started);
        // Before any speech, allow a little extra time to start talking.
        const int needed = heard_speech ? silence_ms : silence_ms + 1500;
        std::string reason;
        if (elapsed >= cap_ms) reason = "20 s cap";
        else if (elapsed >= 1000 && silent_ms >= needed) reason = "silence";
        if (!reason.empty()) {
            if (!micRecordingActive()) break;  // button already stopped it
            std::string status;
            stopMicRecording(*g_cfg, status);
            log_line("end of speech (" + reason + ", " + std::to_string(elapsed) + " ms)");
            if (!status.empty()) notify(status, false);
            break;
        }
    }
}

void wake_loop() {
    WakeDetector det;
    std::string err;
    if (!det.load(g_cfg->wake_library_path, g_cfg->wake_model_path, g_cfg->wake_phrase, err)) {
        g_available = -1;
        notify("[Wake] Wake word unavailable (" + err + "). Button only.", false);
        return;
    }
    det.setMinConfidence(g_cfg->wake_min_confidence);
    g_available = 1;
    log_line("detector ready, phrase \"" + g_cfg->wake_phrase + "\"");
    if (g_armed.load()) notify("[Wake] Lid shut: wake word on. Say \"Hey Sam\".", false);

    std::deque<int16_t> preroll;
    std::vector<int16_t> buf(800);
    Clock::time_point last_busy = Clock::now() - std::chrono::seconds(10);
    Clock::time_point last_fail = Clock::now() - std::chrono::seconds(10);
    Clock::time_point last_stats = Clock::now();
    bool was_capturing = false;
    bool fail_logged = false;

    while (!g_stop.load()) {
        const unsigned gen = g_claim_gen.load();
        const bool busy = micServiceBusy();
        const bool speaking = ttsPlaybackActive();
        if (busy) last_busy = Clock::now();
        const bool muted = busy || speaking || ttsMsSinceLastPlayback() < kCooldownMs ||
                           ms_since(last_busy) < kCooldownMs;

        if (!g_armed.load() || busy) {
            // Disarmed, or the normal recorder owns (or is about to own) the mic.
            if (was_capturing) { close_capture(); was_capturing = false; det.reset(); preroll.clear(); }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        if (!was_capturing) {
            if (ms_since(last_fail) < 3000) { std::this_thread::sleep_for(std::chrono::milliseconds(200)); continue; }
            if (!start_capture(gen)) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; }
            was_capturing = true;
            det.reset();
            preroll.clear();
        }

        int fd;
        { std::lock_guard<std::mutex> lock(g_cap_mutex); fd = g_cap_fd; }
        pollfd p{fd, POLLIN, 0};
        const int pr = ::poll(&p, 1, 200);
        if (pr <= 0) continue;
        const ssize_t n = ::read(fd, buf.data(), buf.size() * sizeof(int16_t));
        if (n <= 0) {
            // arecord exited: mic busy or claimed by the button path.
            close_capture();
            was_capturing = false;
            last_fail = Clock::now();
            if (!fail_logged && g_claim_gen.load() == gen) {
                log_line("capture stopped unexpectedly (mic busy?), retrying every 3 s");
                fail_logged = true;
            }
            continue;
        }
        fail_logged = false;
        const size_t count = size_t(n) / sizeof(int16_t);
        if (muted) { det.reset(); preroll.clear(); continue; }

        preroll.insert(preroll.end(), buf.begin(), buf.begin() + long(count));
        while (preroll.size() > kPrerollMax) preroll.pop_front();

        if (ms_since(last_stats) > 600000) {
            last_stats = Clock::now();
            log_line("armed; noise floor " + std::to_string(int(det.noiseFloor())) +
                     ", gate opens " + std::to_string(det.gateOpens()));
        }

        const bool hit = det.feed(buf.data(), count);
        const std::string note = det.takeRejectNote();
        if (!note.empty()) log_line(note);
        if (!hit) continue;

        // Heard the phrase: hand the mic to the normal recorder.
        const double floor = det.noiseFloor();
        log_line("heard \"" + det.lastText() + "\" (confidence " + std::to_string(int(det.lastConfidence() * 100)) +
                 "%, noise floor " + std::to_string(int(floor)) + ")");
        // Pre-roll = only the audio after the wake phrase ended (Vosk word end
        // time), so "Hey Sam" itself is not sent to STT but a question said
        // straight after it is kept.
        const size_t want = std::min(kPrerollMax, det.lastSamplesAfterPhrase());
        while (preroll.size() > want) preroll.pop_front();
        log_line("pre-roll " + std::to_string(int(want * 1000 / kRate)) + " ms after the wake phrase");
        close_capture();
        was_capturing = false;
        det.reset();
        std::vector<int16_t> pre(preroll.begin(), preroll.end());
        preroll.clear();
        // Beep on the TTS speaker, then wait so it cannot enter the recording
        // or set the detector off. Detection is already paused (mic is closed).
        if (g_cfg->wake_beep) {
            std::string beep_err;
            if (!startConfirmationBeep(*g_cfg, beep_err)) {
                log_line(beep_err.empty() ? std::string("beep failed") : "beep failed: " + beep_err);
            } else {
                waitConfirmationBeep(80);
            }
        }
        // Start recording before printing anything: serial output is slow.
        std::string status;
        const bool ok = startMicRecordingWithPreroll(*g_cfg, pre, status);
        if (ok && micRecordingActive()) notify("[Wake] Heard \"Hey Sam\". Listening...", true);
        else if (!status.empty()) notify(status, false);
        if (ok && micRecordingActive()) endpoint_recording(floor);
        last_busy = Clock::now();
    }
    close_capture();
}
}  // namespace

void wakeStart(AppConfig& config, WakeNotify notify_fn) {
    g_cfg = &config;
    g_notify = std::move(notify_fn);
    g_enabled = config.wake_enabled;
    if (!config.wake_enabled) return;
    if (config.wake_backend != "vosk") {
        notify("[Wake] Unknown wake_backend '" + config.wake_backend + "'. Button only.", false);
        g_available = -1;
        return;
    }
    g_stop = false;
    g_thread = std::thread(wake_loop);
}

void wakeStop() {
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
}

void wakeSetArmed(bool armed) { g_armed = armed; }
bool wakeEnabled() { return g_enabled.load(); }
bool wakeAvailable() { return g_available.load() == 1; }
bool wakeFailed() { return g_available.load() == -1; }
bool wakeArmed() { return g_armed.load(); }

void wakeReleaseMic() {
    std::lock_guard<std::mutex> lock(g_cap_mutex);
    g_claim_gen.fetch_add(1);
    kill_capture_locked();  // the wake thread sees EOF and closes its end
}
