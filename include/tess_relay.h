#pragma once
// "Ask Tess / Ask Helena" relay: lets Sam hold a multi-turn conversation with
// Tess or Helena through the incoming chat API on Dad's desktop
// (POST /chat with {"to":"tess"|"helena"}, GET /chat/<id>, DELETE /chat/<id>).
//
// Only local turns (mic / wake word / serial INT) are routed here; the incoming
// API threads never call it, so a remote sender cannot make Sam talk to them
// (no bot loops). "ask her" / "tell her" / "say goodbye to her" go to the last
// assistant Sam actually spoke to. Settings are read from
// /etc/aimaster/tess_chat.conf on every use (key=value; missing file or
// enabled=false turns the feature off):
//   enabled=true
//   url=http://192.168.1.154:8791
//   token_file=/etc/aimaster/tess_token
//   from=Sam
//   voice=                 optional Piper voice for Tess's replies (full name)
//   helena_voice=          optional Piper voice for Helena's replies
//   idle_seconds=600       local conversation expiry (per target)
//   post_timeout=200       seconds to wait for one POST /chat
//   poll_seconds=420       extra seconds to wait for a warming-up model
#include <functional>
#include <string>

struct TessRelayPlan {
    enum Kind { NONE, SEND, END } kind = NONE;
    bool fresh = false;      // start a new conversation (drop any active one first)
    std::string target = "tess";  // "tess" or "helena"
    // The question must be self-contained: resolve pronouns and context from the
    // conversation, name the subject, and state what Jon wants to know.
    // tryTessRelay() rewrites the parsed text through /v1/relay/rewrite before sending.
    std::string text;        // message to send (SEND) - sign-off text for END
};

struct TessRelayResult {
    bool ok = false;
    bool first = false;      // first reply of this conversation
    bool ended = false;      // conversation closed (sign-off)
    std::string target = "tess";
    std::string sent;
    std::string reply;
    std::string error;       // short spoken-safe reason on failure
};

// True when `line` is an "ask/tell/chat with Tess/Helena" style command and the
// relay is enabled and configured.
bool tessRelayParse(const std::string& line, TessRelayPlan& plan);
// Performs the exchange (blocking, no locks held). notify("asking") is called when
// a new conversation starts, notify("warming") if the model is still loading.
TessRelayResult tessRelayRun(const TessRelayPlan& plan, const std::function<void(const std::string&)>& notify);
// Configured Piper voice for the named target (empty = Sam's voice).
std::string tessRelayVoice(const std::string& target);
