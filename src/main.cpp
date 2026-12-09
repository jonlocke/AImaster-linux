#include "endpoint_utils.hpp"
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <readline/readline.h>
#include <readline/history.h>
#include "config_loader.h"
#include "serial_handler.h"
#include "command_exec.h"
#include "ollama_client.h"
#include "chat_provider.hpp"
#include "utils.h"
#include <jsoncpp/json/json.h>
#include <curl/curl.h>
#include "rag_adapter.hpp"
#include "rag_state.hpp"
#include "rag_int_bridge.hpp"
#include "io_sink.h"
#include "route_context.h"
#include "linux_integrations.hpp"
#include "hid_button.h"
#include "incoming_api.h"
#include "wakeword.h"
#include <atomic>
#include <thread>





namespace fs = std::filesystem;
static const char* HISTORY_FILE = "~/.ollama_cli_history";
static AppConfig* g_main_config = nullptr;
static std::atomic<bool> g_button_thread_stop{false};
static std::thread g_button_thread;
static std::atomic<bool> g_listening_spinner_visible{false};

static void write_listening_status_raw(const std::string& text, bool use_serial) {
    if (use_serial && serial_available) {
        serialSend(text);
    } else {
        std::cout << text;
        std::cout.flush();
    }
}

static void update_listening_spinner(bool visible, bool use_serial) {
    static constexpr char frames[] = {'-', '/', '-', '\\'};
    static std::size_t frame_idx = 0;
    static auto last_tick = std::chrono::steady_clock::time_point::min();
    const bool currently_visible = g_listening_spinner_visible.load(std::memory_order_relaxed);

    if (!visible) {
        g_listening_spinner_visible.store(false, std::memory_order_relaxed);
        return;
    }

    if (use_serial) {
        if (!currently_visible) {
            write_listening_status_raw("[Listening >.....<]\n", true);
            g_listening_spinner_visible.store(true, std::memory_order_relaxed);
        }
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!currently_visible) {
        frame_idx = 0;
        write_listening_status_raw(std::string("\r[Listening ") + frames[frame_idx] + "]", use_serial);
        g_listening_spinner_visible.store(true, std::memory_order_relaxed);
        last_tick = now;
        return;
    }

    if (now - last_tick < std::chrono::milliseconds(150)) return;
    frame_idx = (frame_idx + 1) % 4;
    write_listening_status_raw(std::string("\r[Listening ") + frames[frame_idx] + "]", use_serial);
    last_tick = now;
}



// ---- Startup connectivity check for Ollama ----
static size_t curl_discard_cb(void* contents, size_t size, size_t nmemb, void* userp) {
    // We don't need the body for a ping check
    return size * nmemb;
}

static bool check_ollama_connectivity(const std::string& chat_url, long timeout_seconds, long* http_code_out=nullptr) {
    std::string url = EndpointResolver::deriveTagsEndpoint(chat_url);
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_NOBODY, 0L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_discard_cb);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds); // overall timeout
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, timeout_seconds);
    CURLcode res = curl_easy_perform(curl);
    bool ok = false;
    if (res == CURLE_OK) {
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        if (http_code_out) *http_code_out = code;
        ok = (code >= 200 && code < 500); // if server responds at all, consider reachable
    }
    curl_easy_cleanup(curl);
    return ok;
}


// ---- MODEL command helpers ----
static size_t curl_write_to_string(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total = size * nmemb;
    std::string* s = static_cast<std::string*>(userp);
    s->append((char*)contents, total);
    return total;
}

static std::vector<std::string> fetch_ollama_models(const std::string& chat_url, std::string& error) {
    std::vector<std::string> models;
    std::string url = EndpointResolver::deriveTagsEndpoint(chat_url);

    CURL* curl = curl_easy_init();
    if (!curl) { error = "curl init failed"; return models; }

    std::string response;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        error = std::string("curl error: ") + curl_easy_strerror(res);
        curl_easy_cleanup(curl);
        return models;
    }
    curl_easy_cleanup(curl);

    Json::CharReaderBuilder b;
    Json::Value root;
    std::string errs;
    std::istringstream iss(response);
    if (!Json::parseFromStream(b, iss, &root, &errs)) {
        error = "JSON parse error: " + errs;
        return models;
    }
    if (root.isObject() && root.isMember("models") && root["models"].isArray()) {
        for (const auto& m : root["models"]) {
            if (m.isObject() && m.isMember("name") && m["name"].isString()) {
                models.push_back(m["name"].asString());
            }
        }
    } else {
        error = "unexpected response";
    }
    return models;
}



static bool has_model_name(const std::vector<std::string>& models, const std::string& model) {
    for (const auto& m : models) {
        if (m == model) return true;
        if (m.rfind(model + ":", 0) == 0) return true;
    }
    return false;
}

// Expand tilde in file paths
std::string expandTilde(const std::string& path) {
    if (!path.empty() && path[0] == '~') {
        const char* home = getenv("HOME");
        if (home) {
            return std::string(home) + path.substr(1);
        }
    }
    return path;
}

// --- Completion function ---
char* command_generator(const char* text, int state) {
    static size_t list_index;
    static std::vector<std::string> matches;

    if (state == 0) {
        matches.clear();
        list_index = 0;

        std::string buffer(rl_line_buffer);
        size_t spacePos = buffer.find(' ');

        if (spacePos != std::string::npos) {
            std::string cmd = buffer.substr(0, spacePos);
            if (cmd == "READ") {
                std::string partial(text);
                std::string dir = ".";
                std::string prefix = partial;

                size_t slashPos = partial.find_last_of('/');
                if (slashPos != std::string::npos) {
                    dir = partial.substr(0, slashPos);
                    prefix = partial.substr(slashPos + 1);
                }

                if (fs::exists(dir) && fs::is_directory(dir)) {
                    for (const auto& entry : fs::directory_iterator(dir)) {
                        std::string fname = entry.path().filename().string();
                        if (fname.find(prefix) == 0) {
                            matches.push_back(dir + "/" + fname);
                        }
                    }
                }
            }
        }
    }

    if (list_index < matches.size()) {
        return strdup(matches[list_index++].c_str());
    }
    return nullptr;
}

char** custom_completion(const char* text, int start, int end) {
    (void)end;
    if (start > 0) {
        return rl_completion_matches(text, command_generator);
    }
    return nullptr;
}

static void button_monitor_loop() {
    using namespace std::chrono_literals;
    bool button_ready = false;
    while (!g_button_thread_stop.load(std::memory_order_relaxed)) {
        const bool int_active = SerialINT_IsActive();
        const bool test_mode = ButtonMonitor_IsActive();
        const bool wake_poll = wakeEnabled();  // the case switch is watched even outside INT mode
        const bool should_poll = int_active || test_mode || wake_poll;
        const bool use_serial = int_active;

        update_listening_spinner(int_active && micRecordingActive(), use_serial);

        if (!should_poll) {
            button_ready = false;
            std::this_thread::sleep_for(100ms);
            continue;
        }

        if (!button_ready) {
            button_ready = init_button();
            if (!button_ready) {
                std::this_thread::sleep_for(500ms);
                continue;
            }
        }

        const int state = poll_button();
        if (state != BUTTON_NO_CHANGE) {
            // Lid shut arms wake word mode; lid open (or the button held) is button-only,
            // because the red button cannot be pressed with the lid shut.
            const bool lid_shut = (state == BUTTON_LID_CLOSED);
            // Announce on the first reading too, so a lid that is already
            // open or shut at start-up still appears in the journal.
            static bool wake_state_announced = false;
            if (wake_poll && (lid_shut != wakeArmed() || !wake_state_announced)) {
                wakeSetArmed(lid_shut);
                wake_state_announced = true;
                std::string msg;
                if (lid_shut && wakeAvailable()) msg = "[Wake] Lid shut: wake word on. Say \"Hey Sam\".";
                else if (lid_shut && wakeFailed()) msg = "[Wake] Lid shut, but the wake word is unavailable. Button only.";
                else if (lid_shut) msg = "[Wake] Lid shut: wake word will arm once the detector has loaded.";
                else msg = "[Wake] Lid open: button only.";
                std::fprintf(stderr, "%s\n", msg.c_str());  // journal copy
                setCurrentCommandSource(use_serial ? CommandSource::SERIAL : CommandSource::CONSOLE);
                route_output(msg, true);
                if (!int_active && !test_mode) {
                    rl_on_new_line();
                    rl_redisplay();
                }
            }
            if (!int_active && !test_mode) {
                // Outside INT mode the button itself does nothing, as before.
                std::this_thread::sleep_for(20ms);
                continue;
            }
            update_listening_spinner(false, use_serial);
            const CommandSource src = use_serial ? CommandSource::SERIAL : CommandSource::CONSOLE;
            setCurrentCommandSource(src);
            if (use_serial) {
                route_output("", true);
            }
            if (state == BUTTON_BUTTON_PRESSED && g_main_config) {
                std::string mic_status;
                toggleMicRecording(*g_main_config, mic_status);
                if (test_mode) route_output(std::string("[BTN] ") + button_state_name(state), true);
                route_output(mic_status, true);
                const bool now_recording = micRecordingActive();
                if (now_recording) {
                    update_listening_spinner(true, use_serial);
                } else if (use_serial) {
                    route_output("-> ", false);
                } else {
                    rl_on_new_line();
                    rl_redisplay();
                }
            } else if (test_mode) {
                route_output(std::string("[BTN] ") + button_state_name(state), true);
            } else {
                if (use_serial) {
                    route_output("-> ", false);
                } else {
                    rl_on_new_line();
                    rl_redisplay();
                }
            }
        }

        std::this_thread::sleep_for(20ms);
    }
    update_listening_spinner(false, SerialINT_IsActive());
}

int main() {
    AppConfig config;
    g_main_config = &config;
    if (!loadConfig("config.txt", config)) {
        std::cerr << "Error loading config.txt" << std::endl;
        return 1;
    }
    // After loadConfig("config.txt", config);
setSerialWrapColumns(config.serial_wrap_cols);
AIMaster_RAG_ConfigureRemote(config.ollama_url, config.ollama_model);
setWelcomeMessageFile(config.welcome_message_file);
// Ping Ollama server with 2s timeout (non-fatal)
    {
        long http_code = 0;
        bool ok = check_ollama_connectivity(effectiveApiBase(config), 2, &http_code);
        if (!ok) {
            std::cout << "[Warning] Could not reach provider at " << effectiveChatUrl(config)
                      << " within 2 seconds. Some commands may not work.\n";
        }
    }

    if (effectiveProviderType(config) == "ollama_native") {
        std::string model_err;
        auto models = fetch_ollama_models(effectiveApiBase(config), model_err);
        if (models.empty()) {
            if (!model_err.empty()) {
                std::cout << "[Warning] Unable to verify embedding model availability at startup: "
                          << model_err << "\n";
            }
        } else if (!has_model_name(models, "mxbai-embed-large")) {
            std::cout << "[Warning] Required RAG embedding model 'mxbai-embed-large' is not installed on Ollama host "
                      << config.ollama_url
                      << ". Install it on that host before RAG_INGEST (e.g. 'ollama pull mxbai-embed-large').\n";
        }
    }
setSerialNewlinePolicy(config.serial_newline);  // NEW (CRLF/LFCR/LF/CR)
setSerialSendDelay(config.serial_delay_ms);      // <- make sure this line exists


    if (!initSerial(config.serial_port, config.baudrate)) {
        std::cerr << "Warning: No serial port available. Using console mode." << std::endl;
    }
if (serial_available) {
serialResetTerminal(config);
}
if (serial_available) {
startSerialListener([&](const std::string& line) {
    try {
                setCurrentCommandSource(CommandSource::SERIAL);  // <-- add this line
                if (IsDiagnosticModeEnabled()) {
                    ::fprintf(stderr, "[DIAG] serial listener: setting src=SERIAL\n");
                }


        if (SerialINT_IsActive()) {
            SerialINT_HandleLine(line, config);
        
//serialSend(modelPrompt(config, "> "));
} else {
            Json::Value result = execute_command(line, config, CommandSource::SERIAL);
            const bool prompt_emitted = result.get("prompt_emitted", false).asBool();
            if (!prompt_emitted && !ReadAwait_IsActive()) {
                if (SerialINT_IsActive()) {
                    route_output("-> ", false);
                } else {
                    route_output(modelPrompt(config, "> "), false);
                }
            }
        }
    } catch (...) {
        std::cerr << "[Warning] exception in serial command handler\n";
    }
}, 50);

}

    // Set up tab completion
    rl_attempted_completion_function = custom_completion;
    g_button_thread_stop.store(false, std::memory_order_relaxed);
    g_button_thread = std::thread(button_monitor_loop);

    // Load persistent history
    std::string histFile = expandTilde(HISTORY_FILE);
    read_history(histFile.c_str());

    std::cout << "\033[38;2;255;215;0mAImaster CLI\033[0m\n\033[38;2;255;239;184mType HELP for a list of commands.\033[0m\n";
    {
        std::string mic_status;
        configureMicHotkeyService(config, [&](const std::string& transcript) {
            submitMicTranscript(transcript, config);
        }, mic_status);
        if (!mic_status.empty()) std::cout << mic_status << std::endl;
    }
    wakeStart(config, [](const std::string& msg, bool recording) {
        const bool use_serial = SerialINT_IsActive();
        setCurrentCommandSource(use_serial ? CommandSource::SERIAL : CommandSource::CONSOLE);
        route_output(msg, true);
        if (recording) return;  // the listening spinner takes over in INT mode
        if (use_serial) {
            route_output("-> ", false);
        } else {
            rl_on_new_line();
            rl_redisplay();
        }
    });
    {
        std::string bt_status;
        configureBluetoothReconnectService(config, bt_status);
        if (!bt_status.empty()) std::cout << bt_status << std::endl;
    }
    startIncomingApi(config);  // incoming message API (src/incoming_api.cpp)

    while (true) {
        std::string prompt;
        if (ReadAwait_IsActive()) {
            prompt = ": ";
        } else if (SerialINT_IsActive()) {
            prompt = "-> ";
        } else {
            prompt = "[38;2;255;239;184m" + effectiveModel(config) + "> [0m";
        }

        char* input = readline(prompt.c_str());
        if (!input) break;

        if (*input) {
            add_history(input);
            write_history(histFile.c_str());
        }

        std::string command(input);
        free(input);

        std::string cmd_upper = command;
        std::transform(cmd_upper.begin(), cmd_upper.end(), cmd_upper.begin(), ::toupper);

        // If READ entered with no args → interactive picker
        if (cmd_upper == "READ") {
            std::string context;
            std::cout << "Enter context: ";
            std::getline(std::cin, context);

            std::string filename = pickFile("code");
            if (filename.empty()) continue;

            command = "READ_CTX:" + context + "|FILE:" + filename;
        }

        if (ReadAwait_TryHandleLine(command, config)) { continue; }
{
    std::string cmd_upper_tmp = command; std::transform(cmd_upper_tmp.begin(), cmd_upper_tmp.end(), cmd_upper_tmp.begin(), ::toupper);
    if (cmd_upper_tmp.rfind("READPICK", 0) == 0) {
        std::string ctx; size_t colon = command.find(":"); if (colon != std::string::npos) ctx = command.substr(colon+1);
        std::string folder = "code";
        if (!ctx.empty()) { ReadAwait_StartFolderPickWithContext(config, ctx, folder); }
        else { ReadAwait_StartFolderPickThenAskContext(config, folder); }
        continue;
    }
}
        if (SerialINT_IsActive()) {
            setCurrentCommandSource(CommandSource::CONSOLE);
            SerialINT_HandleLine(command, config);
            continue;
        }

        Json::Value result = execute_command(command, config, CommandSource::CONSOLE);
    }

    // Save history on exit
    write_history(histFile.c_str());
    g_button_thread_stop.store(true, std::memory_order_relaxed);
    if (g_button_thread.joinable()) g_button_thread.join();
    wakeStop();
    stopBluetoothReconnectService();
    stopMicHotkeyService();
    stopIncomingApi();

    return 0;
}
