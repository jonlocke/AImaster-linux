#pragma once
// Incoming message API for AImaster.
//
// A small token-protected HTTP listener (POST /message, GET /health).
// Each accepted message is queued and handled one at a time by a worker
// thread: printed, spoken, and sent to Sam as a user turn
// (see submitIncomingMessage in ollama_client.cpp).
//
// Chat mode (synchronous, per-conversation history kept in memory):
//   POST   /chat        {"from","text","conversation_id"?,"speak"?,"print"?,"voice"?}
//                       -> 200 {"conversation_id","reply","turn"}
//   Optional voice (e.g. "cori", "Cory", "en_GB-cori-medium") is used only when
//   speaking the incoming text. Sam's reply always uses the configured voice.
//   Unknown names fall back to Sam's voice. POST /message accepts the same field.
//   GET    /chat/<id>   conversation history
//   DELETE /chat/<id>   end the conversation
//
// Settings live in /etc/aimaster/incoming_api.conf (key=value), not in
// config.txt, because saveConfig() rewrites config.txt and would drop them.
//   enabled=true
//   bind=192.168.1.215
//   port=8790
//   token_file=/etc/aimaster/api_token
//   max_body=8192
//   max_queue=20
//   chat_timeout=180        seconds POST /chat waits for Sam (504 after)
//   max_conns=16            simultaneous HTTP connections
//   max_conversations=16    oldest evicted beyond this
//   chat_max_turns=20       user turns kept per conversation
//   chat_idle_seconds=3600  idle conversations expire

struct AppConfig;

// Start the listener and worker threads. Never throws; logs and returns if disabled.
void startIncomingApi(AppConfig& config);
// Stop both threads (called on clean exit).
void stopIncomingApi();
