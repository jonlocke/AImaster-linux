#pragma once

#include "config_loader.h"

#include <json/json.h>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

struct SpeakCommandResult {
    bool recognized = false;
    bool enable = false;
    std::string message;
};

struct TTSResponseAudio {
    std::vector<unsigned char> audio_bytes;
    std::string content_type;
};

struct PlaybackDevice {
    std::string id;
    std::string description;
    bool is_default = false;
};

SpeakCommandResult parseSpeakCommand(const std::string& command);
bool applySpeakCommand(const std::string& command, AppConfig& config, SpeakCommandResult& out);
Json::Value buildTTSRequestPayload(const std::string& text, const AppConfig& config);
std::string buildTTSRequestUrl(const AppConfig& config);
bool decodeBase64AudioResponse(const std::string& response_body,
                               TTSResponseAudio& out,
                               std::string& error);
std::vector<PlaybackDevice> listPlaybackDevices(std::string& error);

bool maybeSpeakText(const std::string& text, const AppConfig& config);

// Playback activity, used by wake word mode so Sam cannot wake himself.
bool ttsPlaybackActive();
long long ttsMsSinceLastPlayback();
// Short confirmation beep on the TTS output device (wake word only).
bool startConfirmationBeep(const AppConfig& config, std::string& error);
void waitConfirmationBeep(int extra_ms);

std::vector<std::string> extractSpeakableChunks(std::string& pending_text, bool flush_all);
std::string normalizeSpeechText(const std::string& text);

class StreamingTTSPlayer {
public:
    explicit StreamingTTSPlayer(const AppConfig& config);
    ~StreamingTTSPlayer();

    void pushText(const std::string& text);
    void finish();

private:
    struct PlayItem {
        std::string text;
        std::vector<std::vector<unsigned char>> audio;
    };

    void workerLoop();
    void playbackLoop();

    AppConfig config_;
    std::string pending_text_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<std::string> queue_;
    bool finishing_ = false;
    bool finished_ = false;
    std::thread worker_;

    std::mutex play_mutex_;
    std::condition_variable play_cv_;
    std::queue<PlayItem> play_queue_;
    bool synth_done_ = false;
    std::thread player_;
};
