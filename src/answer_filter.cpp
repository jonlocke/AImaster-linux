#include "answer_filter.h"
#include <cctype>
#include <cstring>

namespace {

// Try to match "<prefix chars>Answer<*_>*:<*_>*" starting at a line start.
// Returns true and sets marker_end (index just after the marker) on success.
bool match_marker_at(const std::string& s, std::size_t line_start, std::size_t& marker_end) {
    std::size_t i = line_start;
    while (i < s.size() && std::strchr(" \t*_#>-", s[i]) && s[i] != '\0') ++i;
    static const char kWord[] = "answer";
    for (std::size_t k = 0; k < 6; ++k, ++i) {
        if (i >= s.size() || std::tolower(static_cast<unsigned char>(s[i])) != kWord[k]) return false;
    }
    while (i < s.size() && (s[i] == '*' || s[i] == '_')) ++i;  // **Answer**:
    if (i >= s.size() || s[i] != ':') return false;
    ++i;
    while (i < s.size() && (s[i] == '*' || s[i] == '_')) ++i;  // **Answer:**
    marker_end = i;
    return true;
}

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// Find the first marker at or after `from_line_start`; returns false if none.
bool find_first(const std::string& s, std::size_t& marker_end) {
    std::size_t ls = 0;
    while (ls <= s.size()) {
        if (match_marker_at(s, ls, marker_end)) return true;
        const std::size_t nl = s.find('\n', ls);
        if (nl == std::string::npos) break;
        ls = nl + 1;
    }
    return false;
}

}  // namespace

std::string extractAnswer(const std::string& raw, bool* found) {
    std::size_t last_end = std::string::npos;
    std::size_t ls = 0;
    while (ls <= raw.size()) {
        std::size_t e = 0;
        if (match_marker_at(raw, ls, e)) last_end = e;
        const std::size_t nl = raw.find('\n', ls);
        if (nl == std::string::npos) break;
        ls = nl + 1;
    }
    if (last_end != std::string::npos) {
        const std::string ans = trim(raw.substr(last_end));
        if (!ans.empty()) {
            if (found) *found = true;
            return ans;
        }
    }
    if (found) *found = false;
    return raw;
}

std::string AnswerFilter::feed(const std::string& chunk) {
    raw_ += chunk;
    if (found_) {
        std::string t = chunk;
        if (lead_strip_) {
            std::size_t i = 0;
            while (i < t.size() && std::strchr(" \t\r\n*_", t[i]) && t[i] != '\0') ++i;
            t.erase(0, i);
            if (!t.empty()) lead_strip_ = false;
        }
        if (!t.empty()) emitted_ = true;
        return t;
    }
    buf_ += chunk;
    std::size_t end = 0;
    if (!find_first(buf_, end)) return std::string();
    found_ = true;
    lead_strip_ = true;
    std::string rest = buf_.substr(end);
    buf_.clear();
    std::size_t i = 0;
    while (i < rest.size() && std::strchr(" \t\r\n*_", rest[i]) && rest[i] != '\0') ++i;
    rest.erase(0, i);
    if (!rest.empty()) { lead_strip_ = false; emitted_ = true; }
    return rest;
}

std::string AnswerFilter::finish() {
    if (found_) {
        if (emitted_) return std::string();
        return raw_;  // marker with nothing after it: do not lose the reply
    }
    std::string out = buf_;
    buf_.clear();
    if (!out.empty()) emitted_ = true;
    return out;
}
