// Incoming message API for AImaster. See include/incoming_api.h.
#include "incoming_api.h"
#include "config_loader.h"
#include "command_exec.h"
#include "ollama_client.h"
#include "route_context.h"

#include <jsoncpp/json/json.h>
#include <curl/curl.h>
#include <set>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <vector>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

void markThreadRemoteOrigin();  // ollama_client.cpp: trading-gate origin marker

namespace {

const char* kConfPath = "/etc/aimaster/incoming_api.conf";

struct ApiSettings {
    bool enabled = true;
    std::string bind = "192.168.1.215";
    int port = 8790;
    std::string token_file = "/etc/aimaster/api_token";
    std::size_t max_body = 8192;
    std::size_t max_queue = 20;
    // chat mode
    int chat_timeout = 180;            // seconds a POST /chat waits for Sam
    std::size_t max_conns = 16;        // simultaneous HTTP connections
    std::size_t max_conversations = 16;
    std::size_t chat_max_turns = 20;   // user turns kept per conversation
    long chat_idle_seconds = 3600;
};

// One synchronous POST /chat request. The HTTP thread waits on cv; the worker fills it in.
struct ChatJob {
    std::string from, text, conv_id;
    bool speak = true, print = true;
    std::mutex m;
    std::condition_variable cv;
    bool started = false, done = false, cancelled = false, ok = false, gone = false;
    std::string reply;
    int turn = 0;
};

struct IncomingMessage {
    unsigned long id = 0;
    std::string from;
    std::string text;
    std::shared_ptr<ChatJob> chat;  // set for /chat jobs, null for /message
    std::string voice;              // resolved Piper name for incoming speech only; empty = Sam's voice
};

struct Conversation {
    std::vector<Json::Value> history;  // committed history (includes the system prompt)
    int turns = 0;
    std::chrono::steady_clock::time_point last_used = std::chrono::steady_clock::now();
};
std::mutex g_conv_mutex;
std::map<std::string, Conversation> g_convs;
std::atomic<std::size_t> g_active_conns{0};

ApiSettings g_settings;
std::string g_token;  // never logged
AppConfig* g_config = nullptr;

std::atomic<bool> g_stop{false};
std::thread g_listener;
std::thread g_worker;

std::mutex g_queue_mutex;
std::condition_variable g_queue_cv;
std::deque<IncomingMessage> g_queue;
unsigned long g_next_id = 1;

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

void log_line(const std::string& s) { std::cerr << "[IncomingAPI] " << s << std::endl; }

void load_settings() {
    std::ifstream in(kConfPath);
    if (!in) return;  // defaults
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = lower(trim(line.substr(0, eq)));
        const std::string val = trim(line.substr(eq + 1));
        try {
            if (key == "enabled") g_settings.enabled = (lower(val) == "true" || val == "1" || lower(val) == "yes");
            else if (key == "bind") g_settings.bind = val;
            else if (key == "port") g_settings.port = std::stoi(val);
            else if (key == "token_file") g_settings.token_file = val;
            else if (key == "max_body") g_settings.max_body = static_cast<std::size_t>(std::stoul(val));
            else if (key == "max_queue") g_settings.max_queue = static_cast<std::size_t>(std::stoul(val));
            else if (key == "chat_timeout") g_settings.chat_timeout = std::stoi(val);
            else if (key == "max_conns") g_settings.max_conns = static_cast<std::size_t>(std::stoul(val));
            else if (key == "max_conversations") g_settings.max_conversations = static_cast<std::size_t>(std::stoul(val));
            else if (key == "chat_max_turns") g_settings.chat_max_turns = static_cast<std::size_t>(std::stoul(val));
            else if (key == "chat_idle_seconds") g_settings.chat_idle_seconds = std::stol(val);
        } catch (...) {
            log_line("Ignoring bad value for " + key);
        }
    }
    if (g_settings.max_body == 0 || g_settings.max_body > 65536) g_settings.max_body = 8192;
    if (g_settings.max_queue == 0 || g_settings.max_queue > 200) g_settings.max_queue = 20;
    if (g_settings.chat_timeout < 5 || g_settings.chat_timeout > 600) g_settings.chat_timeout = 180;
    if (g_settings.max_conns == 0 || g_settings.max_conns > 64) g_settings.max_conns = 16;
    if (g_settings.max_conversations == 0 || g_settings.max_conversations > 200) g_settings.max_conversations = 16;
    if (g_settings.chat_max_turns == 0 || g_settings.chat_max_turns > 200) g_settings.chat_max_turns = 20;
    if (g_settings.chat_idle_seconds < 60) g_settings.chat_idle_seconds = 3600;
}

bool load_token() {
    std::ifstream in(g_settings.token_file);
    if (!in) return false;
    std::string t;
    std::getline(in, t);
    g_token = trim(t);
    return g_token.size() >= 16;
}

bool token_matches(const std::string& presented) {
    // Constant-time compare over the expected length.
    const std::string& want = g_token;
    unsigned char diff = static_cast<unsigned char>(presented.size() != want.size());
    for (std::size_t i = 0; i < want.size(); ++i) {
        const unsigned char a = i < presented.size() ? static_cast<unsigned char>(presented[i]) : 0;
        diff |= static_cast<unsigned char>(a ^ static_cast<unsigned char>(want[i]));
    }
    return diff == 0;
}

// Replace control characters (other than newline/tab) with spaces.
std::string clean_text(const std::string& s, bool single_line) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\r') continue;
        if (c == '\n' || c == '\t') { out.push_back(single_line ? ' ' : static_cast<char>(c)); continue; }
        if (c < 0x20 || c == 0x7f) { out.push_back(' '); continue; }
        out.push_back(static_cast<char>(c));
    }
    return trim(out);
}

void send_all(int fd, const std::string& data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return;
        off += static_cast<std::size_t>(n);
    }
}

void respond(int fd, int code, const std::string& reason, const Json::Value& body) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    const std::string payload = Json::writeString(w, body) + "\n";
    std::ostringstream os;
    os << "HTTP/1.1 " << code << ' ' << reason << "\r\n"
       << "Content-Type: application/json\r\n"
       << "Content-Length: " << payload.size() << "\r\n"
       << "Connection: close\r\n";
    if (code == 401) os << "WWW-Authenticate: Bearer\r\n";
    os << "\r\n" << payload;
    send_all(fd, os.str());
}

void respond_error(int fd, int code, const std::string& reason, const std::string& msg) {
    Json::Value b;
    b["error"] = msg;
    respond(fd, code, reason, b);
}

// Read until predicate satisfied, limit hit, or the overall deadline passes.
bool read_more(int fd, std::string& buf, std::size_t limit,
               std::chrono::steady_clock::time_point deadline) {
    if (buf.size() >= limit) return false;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    char tmp[2048];
    const std::size_t want = std::min(sizeof(tmp), limit - buf.size());
    const ssize_t n = ::recv(fd, tmp, want, 0);
    if (n <= 0) return false;
    buf.append(tmp, static_cast<std::size_t>(n));
    return true;
}


// ---------------- chat mode ----------------

bool valid_conv_id(const std::string& id) {
    if (id.empty() || id.size() > 32) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
}

std::string random_conv_id() {
    static std::mt19937_64 rng{std::random_device{}()};
    static const char* hex = "0123456789abcdef";
    std::string id;
    for (int i = 0; i < 8; ++i) id.push_back(hex[rng() & 0xf]);
    return id;
}

// Caller holds g_conv_mutex.
void purge_idle_locked() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = g_convs.begin(); it != g_convs.end();) {
        if (std::chrono::duration_cast<std::chrono::seconds>(now - it->second.last_used).count() > g_settings.chat_idle_seconds)
            it = g_convs.erase(it);
        else
            ++it;
    }
}

// Find or create (evicting the least recently used when full). Returns true if it already existed.
bool touch_or_create_conv(const std::string& id) {
    std::lock_guard<std::mutex> lock(g_conv_mutex);
    purge_idle_locked();
    auto it = g_convs.find(id);
    if (it != g_convs.end()) { it->second.last_used = std::chrono::steady_clock::now(); return true; }
    while (g_convs.size() >= g_settings.max_conversations) {
        auto oldest = g_convs.begin();
        for (auto i = g_convs.begin(); i != g_convs.end(); ++i)
            if (i->second.last_used < oldest->second.last_used) oldest = i;
        log_line("Evicting conversation " + oldest->first);
        g_convs.erase(oldest);
    }
    g_convs[id] = Conversation{};
    return false;
}

// Keep the system prompt plus the last N user turns.
void trim_history(std::vector<Json::Value>& h) {
    auto role = [](const Json::Value& m) { return m.isObject() ? m.get("role", "").asString() : std::string(); };
    const std::size_t first = (!h.empty() && role(h[0]) == "system") ? 1 : 0;
    std::size_t users = 0;
    for (std::size_t i = first; i < h.size(); ++i) if (role(h[i]) == "user") ++users;
    while (users > g_settings.chat_max_turns) {
        std::size_t next = first + 1;
        while (next < h.size() && role(h[next]) != "user") ++next;
        h.erase(h.begin() + first, h.begin() + next);
        --users;
    }
}

bool parse_bool(const Json::Value& root, const char* key, bool def) {
    if (root.isMember(key) && root[key].isBool()) return root[key].asBool();
    return def;
}


// --- incoming-speech voice (Holly Quick Piper Endpoint /speakers) ---

static size_t curl_to_string(void* ptr, size_t size, size_t nmemb, void* user) {
    auto* s = static_cast<std::string*>(user);
    s->append(static_cast<char*>(ptr), size * nmemb);
    return size * nmemb;
}

// Short names and aliases -> exact Piper model names used on Holly.
std::string canonical_piper_voice(std::string short_name) {
    short_name = lower(short_name);
    if (short_name == "cory") short_name = "cori";
    static const std::pair<const char*, const char*> kMap[] = {
        {"cori", "en_GB-cori-medium"},
        {"corie", "en_GB-cori-medium"},
        {"semaine", "en_GB-semaine-medium"},
        {"southern_english_female", "en_GB-southern_english_female-low"},
        {"northern_english_male", "en_GB-northern_english_male-medium"},
        {"sam", "en_GB-northern_english_male-medium"},
        {"alba", "en_GB-alba-medium"},
        {"jenny", "en_GB-jenny_dioco-medium"},
        {"jenny_dioco", "en_GB-jenny_dioco-medium"},
    };
    for (const auto& p : kMap) if (short_name == p.first) return p.second;
    return {};
}

std::string short_voice_name(const std::string& lower_name) {
    if (lower_name.rfind("en_", 0) == 0) {
        const auto first = lower_name.find('-');
        const auto last = lower_name.rfind('-');
        if (first != std::string::npos && last != first)
            return lower_name.substr(first + 1, last - first - 1);
    }
    return lower_name;
}

std::string speakers_url_from_tts(const std::string& endpoint) {
    auto scheme = endpoint.find("://");
    if (scheme == std::string::npos) return {};
    auto path = endpoint.find('/', scheme + 3);
    const std::string origin = (path == std::string::npos) ? endpoint : endpoint.substr(0, path);
    return origin + "/speakers";
}

std::mutex g_speakers_mutex;
std::set<std::string> g_speakers;
std::chrono::steady_clock::time_point g_speakers_at{};
bool g_speakers_ok = false;

bool refresh_speakers_cache() {
    if (!g_config) return false;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(g_speakers_mutex);
        if (g_speakers_ok && now - g_speakers_at < std::chrono::seconds(300)) return true;
    }
    const std::string url = speakers_url_from_tts(g_config->tts_endpoint_url);
    if (url.empty()) { log_line("Cannot derive /speakers URL from tts_endpoint_url"); return false; }
    std::string body;
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
    const CURLcode rc = curl_easy_perform(curl);
    long http = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || http != 200) {
        log_line("Failed to refresh Holly /speakers (" + url + ")");
        return false;
    }
    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string errs;
    std::istringstream in(body);
    std::set<std::string> voices;
    if (!Json::parseFromStream(rb, in, &root, &errs) || !root.isObject() || !root["voices"].isArray()) {
        log_line("Holly /speakers returned unexpected JSON");
        return false;
    }
    for (const auto& v : root["voices"]) {
        if (v.isString()) {
            const std::string n = lower(trim(v.asString()));
            if (!n.empty()) voices.insert(n);
        }
    }
    if (voices.empty()) { log_line("Holly /speakers listed no voices"); return false; }
    std::lock_guard<std::mutex> lock(g_speakers_mutex);
    g_speakers = std::move(voices);
    g_speakers_at = std::chrono::steady_clock::now();
    g_speakers_ok = true;
    return true;
}

// Returns a Piper model name to use for incoming speech, or empty to keep Sam's voice.
std::string resolve_notice_voice(const Json::Value& root) {
    if (!root.isMember("voice") || root["voice"].isNull()) return {};
    if (!root["voice"].isString()) {
        log_line("Ignoring non-string voice field; falling back to Sam's voice");
        return {};
    }
    const std::string raw = trim(root["voice"].asString());
    if (raw.empty()) return {};
    std::string lowered = lower(raw);
    std::string short_name = short_voice_name(lowered);
    if (short_name == "cory") short_name = "cori";

    const bool cache_ok = refresh_speakers_cache();
    std::set<std::string> speakers;
    {
        std::lock_guard<std::mutex> lock(g_speakers_mutex);
        speakers = g_speakers;
    }
    if (!cache_ok && speakers.empty()) {
        // Built-in list used only when Holly /speakers cannot be reached.
        for (const char* n : {"alba","cori","corie","jenny","jenny_dioco","northern_english_male","sam","semaine","southern_english_female"})
            speakers.insert(n);
        log_line("Using built-in voice list because Holly /speakers was unavailable");
    }

    if (!speakers.count(short_name)) {
        log_line("Unknown voice \"" + raw + "\"; falling back to Sam's voice");
        return {};
    }
    std::string full = canonical_piper_voice(short_name);
    if (full.empty()) full = short_name;
    log_line("Incoming speech voice=" + full + " (requested " + raw + ")");
    return full;
}

void chat_post(int fd, const Json::Value& root, const std::string& from, const std::string& text) {
    std::string conv_id;
    if (root.isMember("conversation_id") && !root["conversation_id"].isNull()) {
        if (!root["conversation_id"].isString() || !valid_conv_id(root["conversation_id"].asString())) {
            respond_error(fd, 400, "Bad Request", "conversation_id must be 1-32 chars of letters, digits, - or _");
            return;
        }
        conv_id = root["conversation_id"].asString();
    } else {
        conv_id = random_conv_id();
    }
    auto job = std::make_shared<ChatJob>();
    job->from = from;
    job->text = text;
    job->conv_id = conv_id;
    job->speak = parse_bool(root, "speak", true);
    job->print = parse_bool(root, "print", true);
    const std::string voice = resolve_notice_voice(root);

    touch_or_create_conv(conv_id);
    unsigned long id = 0;
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        if (g_queue.size() >= g_settings.max_queue) {
            respond_error(fd, 503, "Service Unavailable", "queue full, try later");
            return;
        }
        id = g_next_id++;
        g_queue.push_back(IncomingMessage{id, from, text, job, voice});
    }
    g_queue_cv.notify_one();
    log_line("Chat queued id=" + std::to_string(id) + " conv=" + conv_id + " from=" + from +
             " chars=" + std::to_string(text.size()) + (voice.empty() ? "" : " voice=" + voice));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(g_settings.chat_timeout);
    bool finished = false;
    {
        std::unique_lock<std::mutex> lk(job->m);
        while (!job->done && !g_stop.load() && std::chrono::steady_clock::now() < deadline)
            job->cv.wait_for(lk, std::chrono::milliseconds(500));
        finished = job->done;
        if (!finished) job->cancelled = true;  // worker skips it if it has not started
    }
    Json::Value b;
    b["conversation_id"] = conv_id;
    if (!finished) {
        const bool was_started = job->started;  // benign race: only used for the message text
        b["error"] = was_started ? "timed out waiting for Sam; the turn is still running and its reply will be stored (GET /chat/<id>)"
                                 : "timed out waiting for Sam; the message was not processed";
        respond(fd, 504, "Gateway Timeout", b);
        return;
    }
    if (job->gone) { b["error"] = "conversation was ended while the turn was running"; respond(fd, 410, "Gone", b); return; }
    if (!job->ok) { b["error"] = "Sam did not return a reply (model call failed)"; respond(fd, 502, "Bad Gateway", b); return; }
    b["reply"] = job->reply;
    b["turn"] = job->turn;
    respond(fd, 200, "OK", b);
}

void chat_get(int fd, const std::string& id) {
    Json::Value b;
    {
        std::lock_guard<std::mutex> lock(g_conv_mutex);
        purge_idle_locked();
        auto it = g_convs.find(id);
        if (it == g_convs.end()) { b["error"] = "no such conversation"; respond(fd, 404, "Not Found", b); return; }
        b["conversation_id"] = id;
        b["turns"] = it->second.turns;
        b["idle_seconds"] = static_cast<Json::Int64>(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - it->second.last_used).count());
        b["messages"] = Json::Value(Json::arrayValue);
        for (const auto& m : it->second.history) {
            if (!m.isObject()) continue;
            const std::string role = m.get("role", "").asString();
            if ((role != "user" && role != "assistant") || !m["content"].isString() || m["content"].asString().empty()) continue;
            Json::Value o;
            o["role"] = role;
            o["content"] = m["content"].asString();
            b["messages"].append(o);
        }
    }
    respond(fd, 200, "OK", b);
}

void chat_delete(int fd, const std::string& id) {
    Json::Value b;
    bool erased;
    {
        std::lock_guard<std::mutex> lock(g_conv_mutex);
        erased = g_convs.erase(id) > 0;
    }
    if (!erased) { b["error"] = "no such conversation"; respond(fd, 404, "Not Found", b); return; }
    b["status"] = "deleted";
    b["conversation_id"] = id;
    respond(fd, 200, "OK", b);
}

void handle_connection(int fd) {
    timeval tv{};
    tv.tv_sec = 5;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

    const std::size_t kMaxHeader = 8192;
    std::string buf;
    std::size_t header_end = std::string::npos;
    while ((header_end = buf.find("\r\n\r\n")) == std::string::npos) {
        if (!read_more(fd, buf, kMaxHeader + g_settings.max_body, deadline)) break;
        if (buf.size() > kMaxHeader && buf.find("\r\n\r\n") == std::string::npos) {
            respond_error(fd, 431, "Request Header Fields Too Large", "headers too large");
            return;
        }
    }
    if (header_end == std::string::npos) {
        if (!buf.empty()) respond_error(fd, 400, "Bad Request", "incomplete request");
        return;
    }

    std::istringstream hs(buf.substr(0, header_end));
    std::string request_line;
    std::getline(hs, request_line);
    request_line = trim(request_line);
    std::string method, target, version;
    {
        std::istringstream rl(request_line);
        rl >> method >> target >> version;
    }
    const auto q = target.find('?');
    const std::string path = (q == std::string::npos) ? target : target.substr(0, q);

    std::string auth, content_length, transfer_encoding;
    std::string h;
    while (std::getline(hs, h)) {
        h = trim(h);
        const auto c = h.find(':');
        if (c == std::string::npos) continue;
        const std::string name = lower(trim(h.substr(0, c)));
        const std::string val = trim(h.substr(c + 1));
        if (name == "authorization") auth = val;
        else if (name == "content-length") content_length = val;
        else if (name == "transfer-encoding") transfer_encoding = val;
    }

    if (path == "/health") {
        if (method != "GET" && method != "HEAD") { respond_error(fd, 405, "Method Not Allowed", "use GET"); return; }
        Json::Value b;
        b["status"] = "ok";
        b["service"] = "aimaster-incoming";
        respond(fd, 200, "OK", b);
        return;
    }
    const bool is_message = (path == "/message");
    const bool is_chat = (path == "/chat");
    std::string chat_id;
    const bool is_chat_id = path.rfind("/chat/", 0) == 0;
    if (is_chat_id) chat_id = path.substr(6);
    if (!is_message && !is_chat && !is_chat_id) { respond_error(fd, 404, "Not Found", "not found"); return; }

    // Auth before anything else about the body.
    std::string presented;
    if (auth.size() > 7 && lower(auth.substr(0, 7)) == "bearer ") presented = trim(auth.substr(7));
    if (presented.empty() || !token_matches(presented)) {
        log_line("Rejected request without a valid token");
        respond_error(fd, 401, "Unauthorized", "missing or invalid bearer token");
        return;
    }

    if (is_chat_id) {
        if (!valid_conv_id(chat_id)) { respond_error(fd, 400, "Bad Request", "bad conversation id"); return; }
        if (method == "GET") { chat_get(fd, chat_id); return; }
        if (method == "DELETE") { chat_delete(fd, chat_id); return; }
        respond_error(fd, 405, "Method Not Allowed", "use GET or DELETE");
        return;
    }
    if (method != "POST") { respond_error(fd, 405, "Method Not Allowed", "use POST"); return; }
    if (!transfer_encoding.empty()) { respond_error(fd, 411, "Length Required", "send Content-Length, not chunked"); return; }

    std::size_t len = 0;
    try {
        if (content_length.empty() || !std::all_of(content_length.begin(), content_length.end(), ::isdigit))
            throw std::invalid_argument("cl");
        len = static_cast<std::size_t>(std::stoul(content_length));
    } catch (...) {
        respond_error(fd, 411, "Length Required", "Content-Length required");
        return;
    }
    if (len > g_settings.max_body) { respond_error(fd, 413, "Payload Too Large", "body too large"); return; }

    const std::size_t body_start = header_end + 4;
    while (buf.size() < body_start + len) {
        if (!read_more(fd, buf, body_start + len, deadline)) break;
    }
    if (buf.size() < body_start + len) { respond_error(fd, 400, "Bad Request", "incomplete body"); return; }
    const std::string body = buf.substr(body_start, len);

    Json::CharReaderBuilder rb;
    Json::Value root;
    std::string errs;
    std::istringstream bs(body);
    if (!Json::parseFromStream(rb, bs, &root, &errs) || !root.isObject()) {
        respond_error(fd, 400, "Bad Request", "body must be a JSON object");
        return;
    }
    if (!root.isMember("text") || !root["text"].isString()) {
        respond_error(fd, 400, "Bad Request", "\"text\" (string) is required");
        return;
    }
    std::string text = clean_text(root["text"].asString(), false);
    std::string from = root.isMember("from") && root["from"].isString()
                           ? clean_text(root["from"].asString(), true) : std::string();
    if (from.empty()) from = "unknown";
    if (from.size() > 64) from.resize(64);
    if (text.empty()) { respond_error(fd, 400, "Bad Request", "\"text\" is empty"); return; }

    if (is_chat) { chat_post(fd, root, from, text); return; }

    const std::string voice = resolve_notice_voice(root);
    unsigned long id = 0;
    std::size_t depth = 0;
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        if (g_queue.size() >= g_settings.max_queue) {
            respond_error(fd, 503, "Service Unavailable", "queue full, try later");
            return;
        }
        id = g_next_id++;
        g_queue.push_back(IncomingMessage{id, from, text, nullptr, voice});
        depth = g_queue.size();
    }
    g_queue_cv.notify_one();
    log_line("Queued id=" + std::to_string(id) + " from=" + from + " chars=" + std::to_string(text.size()) +
             (voice.empty() ? "" : " voice=" + voice));

    Json::Value b;
    b["status"] = "queued";
    b["id"] = static_cast<Json::UInt64>(id);
    b["queue_position"] = static_cast<Json::UInt64>(depth);
    respond(fd, 202, "Accepted", b);
}

int open_listener() {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(g_settings.port));
    if (inet_pton(AF_INET, g_settings.bind.c_str(), &addr.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 8) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void listener_loop() {
    int lfd = -1;
    bool warned = false;
    while (!g_stop.load()) {
        if (lfd < 0) {
            lfd = open_listener();
            if (lfd < 0) {
                // Address may not be up yet (DHCP on wlan0); keep retrying.
                if (!warned) log_line(std::string("Bind to ") + g_settings.bind + ":" + std::to_string(g_settings.port) +
                                      " failed (" + std::strerror(errno) + "); retrying every 5s");
                warned = true;
                for (int i = 0; i < 50 && !g_stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            log_line("Listening on http://" + g_settings.bind + ":" + std::to_string(g_settings.port));
        }
        pollfd p{lfd, POLLIN, 0};
        const int r = ::poll(&p, 1, 500);
        if (r <= 0) continue;
        const int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        if (g_active_conns.load() >= g_settings.max_conns) {
            respond_error(cfd, 503, "Service Unavailable", "too many connections");
            ::shutdown(cfd, SHUT_RDWR);
            ::close(cfd);
            continue;
        }
        ++g_active_conns;
        try {
            std::thread([cfd]() {
                markThreadRemoteOrigin();
                try {
                    handle_connection(cfd);
                } catch (...) {
                    log_line("Exception while handling a request");
                }
                ::shutdown(cfd, SHUT_RDWR);
                ::close(cfd);
                --g_active_conns;
            }).detach();
        } catch (...) {
            --g_active_conns;
            ::close(cfd);
        }
    }
    if (lfd >= 0) ::close(lfd);
}


void process_chat(IncomingMessage& msg) {
    ChatJob& job = *msg.chat;
    {
        std::lock_guard<std::mutex> lk(job.m);
        if (job.cancelled) { job.done = true; job.cv.notify_all(); log_line("Chat id=" + std::to_string(msg.id) + " cancelled before start"); return; }
        job.started = true;
    }
    std::vector<Json::Value> hist;
    {
        std::lock_guard<std::mutex> lock(g_conv_mutex);
        auto it = g_convs.find(job.conv_id);
        if (it == g_convs.end()) { job.gone = true; }
        else { hist = it->second.history; it->second.last_used = std::chrono::steady_clock::now(); }
    }
    bool ok = false;
    std::string reply;
    int turn = 0;
    if (!job.gone) {
        setCurrentCommandSource(SerialINT_IsActive() ? CommandSource::SERIAL : CommandSource::CONSOLE);
        log_line("Chat processing id=" + std::to_string(msg.id) + " conv=" + job.conv_id + " from=" + job.from);
        try {
            ok = submitChatTurn(job.conv_id, job.from, job.text, *g_config, hist, job.speak, job.print, &reply, msg.voice);
        } catch (...) {
            log_line("Exception while processing chat id=" + std::to_string(msg.id));
        }
        if (ok) {
            trim_history(hist);
            std::lock_guard<std::mutex> lock(g_conv_mutex);
            auto it = g_convs.find(job.conv_id);
            if (it == g_convs.end()) { job.gone = true; }
            else {
                it->second.history = std::move(hist);
                it->second.turns++;
                it->second.last_used = std::chrono::steady_clock::now();
                turn = it->second.turns;
            }
        }
        log_line("Chat done id=" + std::to_string(msg.id) + (ok ? " ok" : " FAILED") +
                 " reply_chars=" + std::to_string(reply.size()));
    }
    std::lock_guard<std::mutex> lk(job.m);
    job.ok = ok;
    job.reply = reply;
    job.turn = turn;
    job.done = true;
    job.cv.notify_all();
}

void worker_loop() {
    markThreadRemoteOrigin();  // API turns never carry the local-origin marker
    while (true) {
        IncomingMessage msg;
        {
            std::unique_lock<std::mutex> lock(g_queue_mutex);
            g_queue_cv.wait(lock, [] { return g_stop.load() || !g_queue.empty(); });
            if (g_stop.load()) return;
            msg = g_queue.front();
            g_queue.pop_front();
        }
        if (!g_config) continue;
        if (msg.chat) { process_chat(msg); continue; }
        // Route output the same way the HID button thread does.
        setCurrentCommandSource(SerialINT_IsActive() ? CommandSource::SERIAL : CommandSource::CONSOLE);
        log_line("Processing id=" + std::to_string(msg.id) + " from=" + msg.from);
        try {
            std::string reply;
            const bool ok = submitIncomingMessage(msg.from, msg.text, *g_config, &reply, msg.voice);
            log_line("Done id=" + std::to_string(msg.id) + (ok ? " ok" : " FAILED") +
                     " reply_chars=" + std::to_string(reply.size()));
        } catch (...) {
            log_line("Exception while processing id=" + std::to_string(msg.id));
        }
    }
}

}  // namespace

void startIncomingApi(AppConfig& config) {
    load_settings();
    if (!g_settings.enabled) { log_line("Disabled in " + std::string(kConfPath)); return; }
    if (!load_token()) {
        log_line("Not started: token file " + g_settings.token_file + " missing, unreadable or too short");
        return;
    }
    if (g_settings.port <= 0 || g_settings.port > 65535) { log_line("Not started: bad port"); return; }
    g_config = &config;
    g_stop.store(false);
    g_worker = std::thread(worker_loop);
    g_listener = std::thread(listener_loop);
}

void stopIncomingApi() {
    g_stop.store(true);
    g_queue_cv.notify_all();
    if (g_listener.joinable()) g_listener.join();
    if (g_worker.joinable()) g_worker.join();
    for (int i = 0; i < 30 && g_active_conns.load() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
}
