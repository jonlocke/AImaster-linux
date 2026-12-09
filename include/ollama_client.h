#pragma once
#include <string>
#include <vector>
#include <json/json.h>

struct AppConfig; // defined in config_loader.h

// Prompt helper used by both console and serial paths.
// Outside INT: suffix "> "  |  Inside INT: suffix "-> "
std::string modelPrompt(const AppConfig& cfg, const char* suffix);

// Main command dispatcher (console & serial share this).
Json::Value processCommand(const std::string& command, AppConfig& config);

// True when DIAG mode is currently enabled.
bool IsDiagnosticModeEnabled();

// Serial interactive mode hooks used by main/serial listener.
bool SerialINT_IsActive();
void SerialINT_Start(AppConfig& config);
void SerialINT_HandleLine(const std::string& line, AppConfig& config);

// Non-blocking READ (interactive)
bool ReadAwait_IsActive();
void ReadAwait_Start(AppConfig& config);
void ReadAwait_StartWithFile(AppConfig& config, const std::string& filename);
void ReadAwait_StartFolderPickWithContext(AppConfig& config, const std::string& ctx, const std::string& dir);
void ReadAwait_StartFolderPickThenAskContext(AppConfig& config, const std::string& dir);
void ReadAwait_HandleLine(const std::string& line, AppConfig& config);

bool ReadAwait_TryHandleLine(const std::string& line, AppConfig& config);

// Inject a transcribed microphone turn into the shared conversation.
void submitMicTranscript(const std::string& transcript, AppConfig& config);

// Inject a message received by the incoming API (src/incoming_api.cpp):
// print it, speak it, and ask the model to propose a solution.
// Chat-mode turn: uses the supplied per-conversation history (not the local session).
bool submitChatTurn(const std::string& conv_id, const std::string& from, const std::string& text,
                    AppConfig& config, std::vector<Json::Value>& history,
                    bool speak, bool print, std::string* reply_out,
                    const std::string& notice_voice = {});

bool submitIncomingMessage(const std::string& from, const std::string& text,
                           AppConfig& config, std::string* reply_out,
                           const std::string& notice_voice = {});

bool ButtonMonitor_IsActive();
void ButtonMonitor_SetActive(bool enabled);
