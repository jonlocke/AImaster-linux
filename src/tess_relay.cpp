#include "tess_relay.h"

#include <curl/curl.h>
#include <json/json.h>

#include <algorithm>
#include <cstdlib>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace {

const char* kConfPath = "/etc/aimaster/tess_chat.conf";
// Test hook: TESS_RELAY_CONF points the relay at another config file (used by tests/tess_relay_parse_test.cpp).
const char* conf_path() {
    const char* e = std::getenv("TESS_RELAY_CONF");
    return (e && *e) ? e : kConfPath;
}
const char* kSignOffTess = "Lovely chatting, Tess, take care, bye for now.";
const char* kSignOffHelena = "Lovely chatting, Helena, take care, bye for now.";

std::string display_name(const std::string& target) {
    return target == "helena" ? "Helena" : "Tess";
}
std::string sign_off(const std::string& target) {
    return target == "helena" ? kSignOffHelena : kSignOffTess;
}

struct Settings {
    bool enabled = false;
    std::string url;
    std::string token_file = "/etc/aimaster/tess_token";
    std::string from = "Sam";
    std::string voice;
    std::string helena_voice;
    long idle_seconds = 600;
    long post_timeout = 200;
    long poll_seconds = 420;
};

std::string trim(std::string s) {
    auto ns = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), ns));
    s.erase(std::find_if(s.rbegin(), s.rend(), ns).base(), s.end());
    return s;
}

Settings load_settings() {
    Settings s;
    std::ifstream f(conf_path());
    if (!f) return s;
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        try {
            if (k == "enabled") s.enabled = (v == "true" || v == "1" || v == "yes");
            else if (k == "url") s.url = v;
            else if (k == "token_file") s.token_file = v;
            else if (k == "from") s.from = v;
            else if (k == "voice") s.voice = v;
            else if (k == "helena_voice") s.helena_voice = v;
            else if (k == "idle_seconds") s.idle_seconds = std::stol(v);
            else if (k == "post_timeout") s.post_timeout = std::stol(v);
            else if (k == "poll_seconds") s.poll_seconds = std::stol(v);
        } catch (...) {}
    }
    while (!s.url.empty() && s.url.back() == '/') s.url.pop_back();
    if (s.url.empty()) s.enabled = false;
    return s;
}

std::string read_token(const std::string& path) {
    std::ifstream f(path);
    std::string t;
    if (f) std::getline(f, t);
    return trim(t);
}

// ---- conversation state (one active conversation per target) ----
struct ConvState {
    std::string id;
    std::chrono::steady_clock::time_point last{};
};
std::mutex g_mu;
ConvState g_conv_tess, g_conv_helena;
std::string g_last_who;  // last target Sam actually spoke to ("tess" or "helena")

ConvState& conv_for(const std::string& target) {
    return target == "helena" ? g_conv_helena : g_conv_tess;
}

bool active_locked(const Settings& s, const std::string& target) {
    ConvState& c = conv_for(target);
    if (c.id.empty()) return false;
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - c.last).count();
    if (age > s.idle_seconds) { c.id.clear(); return false; }
    return true;
}

// ---- tokenising for the command parser ----
std::string norm(const std::string& w) {
    std::string o;
    for (unsigned char c : w) if (std::isalnum(c) || c == '\'') o.push_back(static_cast<char>(std::tolower(c)));
    return o;
}

struct Words {
    std::vector<std::string> orig, n;
};

Words split(const std::string& line) {
    Words w;
    std::istringstream is(line);
    std::string t;
    while (is >> t) {
        const std::string nn = norm(t);
        if (nn.empty()) continue;
        w.orig.push_back(t);
        w.n.push_back(nn);
    }
    return w;
}

bool match_at(const Words& w, size_t pos, const std::vector<std::string>& phrase) {
    if (pos + phrase.size() > w.n.size()) return false;
    for (size_t i = 0; i < phrase.size(); ++i) if (w.n[pos + i] != phrase[i]) return false;
    return true;
}

std::vector<std::string> ph(const std::string& s) {
    std::vector<std::string> v;
    std::istringstream is(s);
    std::string t;
    while (is >> t) v.push_back(t);
    return v;
}

std::string rest_from(const Words& w, size_t pos) {
    std::string out;
    for (size_t i = pos; i < w.orig.size(); ++i) { if (!out.empty()) out += ' '; out += w.orig[i]; }
    return trim(out);
}

std::string strip_emoji(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size();) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        const size_t len = c >= 0xF0 ? 4 : (c >= 0xE0 ? 3 : (c >= 0xC0 ? 2 : 1));
        const bool variation = (c == 0xEF && i + 2 < in.size() && static_cast<unsigned char>(in[i + 1]) == 0xB8);
        if (len != 4 && !variation) out.append(in, i, len);
        i += len;
    }
    return trim(out);
}

// "ask Tess what she likes" -> "what you like": address Tess directly.
std::string second_person(Words& w, size_t pos) {
    std::string out;
    for (size_t i = pos; i < w.orig.size(); ++i) {
        std::string t = w.orig[i];
        const std::string n = w.n[i];
        std::string trail;
        while (!t.empty() && std::ispunct(static_cast<unsigned char>(t.back())) && t.back() != '\'') { trail.insert(trail.begin(), t.back()); t.pop_back(); }
        std::string rep;
        const bool last = (i + 1 == w.orig.size());
        if (n == "she") rep = "you";
        else if (n == "she's") rep = "you're";
        else if (n == "herself") rep = "yourself";
        else if (n == "her") rep = (last || !trail.empty()) ? "you" : "your";
        if (n == "she" && i + 1 < w.orig.size()) {  // fix verb agreement: "she thinks" -> "you think"
            std::string v = w.orig[i + 1], vn = w.n[i + 1], vtrail;
            while (!v.empty() && std::ispunct(static_cast<unsigned char>(v.back())) && v.back() != '\'') { vtrail.insert(vtrail.begin(), v.back()); v.pop_back(); }
            std::string nv;
            if (vn == "is") nv = "are"; else if (vn == "was") nv = "were"; else if (vn == "has") nv = "have";
            else if (vn == "does") nv = "do"; else if (vn == "doesn't") nv = "don't"; else if (vn == "isn't") nv = "aren't";
            else if (vn == "wasn't") nv = "weren't"; else if (vn == "hasn't") nv = "haven't";
            else if (vn.size() > 3 && vn.back() == 's' && vn[vn.size() - 2] != 's') nv = v.substr(0, v.size() - 1);
            if (!nv.empty()) { w.orig[i + 1] = nv + vtrail; }
        }
        if (!rep.empty()) {
            if (!t.empty() && std::isupper(static_cast<unsigned char>(t[0]))) rep[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(rep[0])));
            t = rep;
        }
        if (!out.empty()) out += ' ';
        out += t + trail;
    }
    return trim(out);
}

std::string capitalise(std::string s) {
    if (!s.empty()) s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    return s;
}

// ---- HTTP ----
size_t wr(void* p, size_t sz, size_t n, void* ud) {
    static_cast<std::string*>(ud)->append(static_cast<const char*>(p), sz * n);
    return sz * n;
}

struct Http { long code = 0; std::string body; std::string curl_err; };

Http http(const Settings& s, const std::string& token, const char* method, const std::string& path,
          const std::string& body, long timeout) {
    Http r;
    CURL* c = curl_easy_init();
    if (!c) { r.curl_err = "curl init failed"; return r; }
    const std::string url = s.url + path;
    curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, ("Authorization: Bearer " + token).c_str());
    if (!body.empty()) hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    if (!body.empty()) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wr);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    const CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK) r.curl_err = curl_easy_strerror(rc);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    return r;
}

Json::Value parse(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder b;
    std::string errs;
    std::istringstream is(s);
    if (!Json::parseFromStream(b, is, &v, &errs) || !v.isObject()) return Json::Value(Json::objectValue);
    return v;
}

std::string write_json(const Json::Value& v) {
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    return Json::writeString(b, v);
}

void log(const std::string& m) { std::cerr << "[TessRelay] " << m << std::endl; }

}  // namespace

std::string tessRelayVoice(const std::string& target) {
    const Settings s = load_settings();
    return target == "helena" ? s.helena_voice : s.voice;
}

bool tessRelayParse(const std::string& line, TessRelayPlan& plan) {
    const Settings s = load_settings();
    if (!s.enabled) return false;
    Words w = split(line);
    if (w.n.empty() || w.n.size() > 120) return false;

    std::string last_who;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        last_who = g_last_who;
    }

    // skip leading wake word / politeness
    size_t i = 0;
    static const std::vector<std::vector<std::string>> fillers = {
        ph("hey sam"), ph("sam"), ph("please"), ph("can you"), ph("could you"), ph("would you"), ph("will you"),
        ph("i want you to"), ph("i would like you to"), ph("i'd like you to"), ph("go and"), ph("and"), ph("then"),
        ph("now"), ph("ok"), ph("okay")};
    for (bool again = true; again;) {
        again = false;
        for (const auto& f : fillers) if (match_at(w, i, f)) { i += f.size(); again = true; break; }
    }

    struct Rule { std::string words; int kind; std::string target; };
    // kind: 0 send, 1 send-fresh, 2 end, 3 send-to-last, 4 end-to-last
    std::vector<Rule> rules;
    const char* names[] = {"tess", "helena"};
    for (const char* n : names) {
        const std::string N = n;
        rules.push_back({"start a new chat with " + N, 1, N});
        rules.push_back({"start a new conversation with " + N, 1, N});
        rules.push_back({"start over with " + N, 1, N});
        rules.push_back({"begin a new chat with " + N, 1, N});
        rules.push_back({"new conversation with " + N, 1, N});
        rules.push_back({"say goodbye to " + N, 2, N});
        rules.push_back({"say bye to " + N, 2, N});
        rules.push_back({"say goodnight to " + N, 2, N});
        rules.push_back({"end the chat with " + N, 2, N});
        rules.push_back({"end the conversation with " + N, 2, N});
        rules.push_back({"end chat with " + N, 2, N});
        rules.push_back({"stop talking to " + N, 2, N});
        rules.push_back({"stop chatting with " + N, 2, N});
        rules.push_back({"finish chatting with " + N, 2, N});
        rules.push_back({"goodbye " + N, 2, N});
        rules.push_back({"bye " + N, 2, N});
        rules.push_back({"say hello to " + N, 0, N});
        rules.push_back({"say hi to " + N, 0, N});
        rules.push_back({"say to " + N, 0, N});
        rules.push_back({"ask " + N, 0, N});
        rules.push_back({"tell " + N, 0, N});
        rules.push_back({"chat with " + N, 0, N});
        rules.push_back({"chat to " + N, 0, N});
        rules.push_back({"talk to " + N, 0, N});
        rules.push_back({"talk with " + N, 0, N});
        rules.push_back({"speak to " + N, 0, N});
        rules.push_back({"speak with " + N, 0, N});
        rules.push_back({"check with " + N, 0, N});
        rules.push_back({"message " + N, 0, N});
    }
    rules.push_back({"say goodbye to her", 4, ""});
    rules.push_back({"say bye to her", 4, ""});
    rules.push_back({"ask her", 3, ""});
    rules.push_back({"tell her", 3, ""});
    rules.push_back({"say to her", 3, ""});

    for (const auto& r : rules) {
        const auto p = ph(r.words);
        if (!match_at(w, i, p)) continue;
        std::string target = r.target;
        if (r.kind == 3 || r.kind == 4) {
            if (last_who.empty()) return false;
            target = last_who;
        }
        plan.target = target;
        const std::string who = display_name(target);
        bool active;
        { std::lock_guard<std::mutex> lk(g_mu); active = active_locked(s, target); }
        const bool direct = r.words.rfind("ask", 0) == 0 || r.words.rfind("tell", 0) == 0 || r.words.rfind("say to", 0) == 0 ||
                            r.words.rfind("message", 0) == 0 || r.words.rfind("check", 0) == 0;
        std::string rest = direct ? second_person(w, i + p.size()) : rest_from(w, i + p.size());
        if (r.kind == 2 || r.kind == 4) {
            if (!active) {
                plan.kind = TessRelayPlan::END; plan.text.clear(); return true;
            }
            plan.kind = TessRelayPlan::END; plan.text = sign_off(target); return true;
        }
        if (r.words.rfind("say hello", 0) == 0 || r.words.rfind("say hi", 0) == 0)
            rest = rest.empty() ? ("Hello " + who + ", it's Sam.") : ("Hello " + who + ", it's Sam. " + capitalise(rest));
        const bool was_question = direct && !rest.empty() && rest.back() == '?';
        while (!rest.empty() && (rest.back() == '.' || rest.back() == '?' || rest.back() == '!')) rest.pop_back();
        std::string rn = norm(rest.substr(0, rest.find(' ')));
        if (rn == "to" && rest.find(' ') != std::string::npos) rest = rest.substr(rest.find(' ') + 1);
        if (norm(rest.substr(0, rest.find(' '))) == "about" && rest.find(' ') != std::string::npos) {
            if (r.words.rfind("ask", 0) == 0) rest = "What can you tell me " + rest + "?";
            else if (r.words.rfind("tell", 0) == 0) rest = "I wanted to tell you " + rest + ".";
            else rest = "Hello " + who + ", it's Sam. Jon would like me to have a chat with you " + rest + ".";
        }
        if (direct && r.words.rfind("ask", 0) == 0 && !rest.empty() && rest.back() != '?') {
            const std::string fw = norm(rest.substr(0, rest.find(' ')));
            static const char* wh[] = {"what","who","where","when","why","how","which","do","does","is","are","can","could","will","would","did","have"};
            for (const char* q : wh) if (fw == q) { rest += '?'; break; }
        }
        (void)was_question;
        if (rest.empty()) rest = "Hello " + who + ", it's Sam. Jon would like me to have a chat with you.";
        plan.kind = TessRelayPlan::SEND;
        plan.fresh = (r.kind == 1);
        plan.text = capitalise(rest);
        return true;
    }

    // Mention anywhere (Jon, 13 Dec 2026): "How is tess doing" should reach Tess, not be answered by Sam.
    // If exactly one of Tess / Helena is named anywhere in the message, relay the whole message to her.
    // Two different names, or none, stays with Sam. Questions ABOUT Sam's own work are not special-cased.
    {
        std::string found;
        int distinct = 0;
        for (size_t k = 0; k < w.n.size(); ++k) {
            std::string n = w.n[k];
            if (n.size() > 2 && n.compare(n.size() - 2, 2, "'s") == 0) n.resize(n.size() - 2);
            std::string t;
            if (n == "tess") t = "tess";
            else if (n == "helena" || n == "liz") t = "helena";
            if (t.empty()) continue;
            if (found.empty()) { found = t; distinct = 1; }
            else if (found != t) { distinct = 2; break; }
        }
        if (distinct == 1) {
            plan.kind = TessRelayPlan::SEND;
            plan.fresh = false;
            plan.target = found;
            std::string text = rest_from(w, i);
            if (text.empty()) text = rest_from(w, 0);
            plan.text = text;
            return true;
        }
    }
    return false;
}

TessRelayResult tessRelayRun(const TessRelayPlan& plan, const std::function<void(const std::string&)>& notify) {
    TessRelayResult res;
    const Settings s = load_settings();
    const std::string target = plan.target.empty() ? "tess" : plan.target;
    const std::string who = display_name(target);
    res.target = target;
    if (!s.enabled) { res.error = who + " chat is not configured."; return res; }
    const std::string token = read_token(s.token_file);
    if (token.empty()) { res.error = "I can't read the chat token."; return res; }

    std::string conv;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (active_locked(s, target)) conv = conv_for(target).id;
    }

    if (plan.kind == TessRelayPlan::END) {
        if (conv.empty()) { res.ok = true; res.ended = true; res.reply.clear(); return res; }
    }
    if (plan.fresh && !conv.empty()) {
        http(s, token, "DELETE", "/chat/" + conv, "", 15);
        std::lock_guard<std::mutex> lk(g_mu);
        conv_for(target).id.clear();
        conv.clear();
    }
    res.first = conv.empty();
    res.sent = plan.text;
    if (res.first && plan.kind == TessRelayPlan::SEND && notify) notify("asking");

    Json::Value body(Json::objectValue);
    body["from"] = s.from;
    body["text"] = plan.text;
    body["to"] = target;
    if (!conv.empty()) body["conversation_id"] = conv;
    Http r = http(s, token, "POST", "/chat", write_json(body), s.post_timeout);
    if (!r.curl_err.empty() && r.code == 0) {
        log("POST /chat failed: " + r.curl_err);
        res.error = "I couldn't reach " + who + ".";
        return res;
    }
    Json::Value j = parse(r.body);
    const std::string cid = j.get("conversation_id", conv).asString();
    if (r.code == 200 && j.isMember("reply")) {
        res.ok = true; res.reply = j["reply"].asString();
    } else if (r.code == 504 && !cid.empty() && j.get("error", "").asString().find("not processed") == std::string::npos) {
        if (notify) notify("warming");
        const int t0 = j.get("turns", 0).asInt();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(s.poll_seconds);
        while (std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            Http g = http(s, token, "GET", "/chat/" + cid, "", 20);
            if (g.code != 200) continue;
            Json::Value gj = parse(g.body);
            if (gj.get("status", "").asString() != "idle") continue;
            if (gj.get("turns", 0).asInt() > t0 && gj["messages"].isArray() && !gj["messages"].empty()) {
                res.ok = true;
                res.reply = gj["messages"][gj["messages"].size() - 1].get("content", "").asString();
            } else {
                res.error = who + " didn't manage to answer.";
            }
            break;
        }
        if (!res.ok && res.error.empty()) res.error = who + " took too long to answer.";
    } else if (r.code == 401) {
        res.error = who + " rejected my token.";
    } else if (r.code == 409) {
        res.error = who + " is still answering my last message.";
    } else {
        log("POST /chat HTTP " + std::to_string(r.code) + " " + j.get("error", "").asString());
        res.error = who + " didn't answer.";
    }

    res.reply = strip_emoji(res.reply);
    if (res.ok && res.reply.empty()) { res.ok = false; res.error = who + " sent an empty reply."; }
    if (res.ok) {
        if (plan.kind == TessRelayPlan::END) {
            http(s, token, "DELETE", "/chat/" + cid, "", 15);
            std::lock_guard<std::mutex> lk(g_mu);
            conv_for(target).id.clear();
            g_last_who = target;
            res.ended = true;
        } else {
            std::lock_guard<std::mutex> lk(g_mu);
            ConvState& c = conv_for(target);
            c.id = cid;
            c.last = std::chrono::steady_clock::now();
            g_last_who = target;
        }
    } else if (!cid.empty() && conv.empty() && r.code != 200) {
        // a brand-new conversation that failed: don't leave it dangling
        http(s, token, "DELETE", "/chat/" + cid, "", 15);
    }
    return res;
}
