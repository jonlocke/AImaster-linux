#pragma once
// Answer-marker filter for Sam's final spoken reply.
//
// Sam is told to start the part meant for the listener with "Answer:" (at the
// start of a line; markdown such as **Answer:** is tolerated). Only text after
// the marker is spoken, printed and stored. If no marker appears, the full text
// is used so nothing is lost.
//
// This is applied ONLY to final text replies. Tool-call messages, tool results
// and intermediate assistant turns in a tool loop never go through it.
#include <string>

// Whole-reply form: text after the LAST marker (trimmed), or the raw text when
// there is no marker or nothing follows it. *found reports whether one was used.
std::string extractAnswer(const std::string& raw, bool* found = nullptr);

// Streaming form: buffers until the first marker appears, then passes through
// what follows. finish() flushes; with no marker it returns the whole buffered
// reply (fallback).
class AnswerFilter {
public:
    std::string feed(const std::string& chunk);   // text that is safe to emit now
    std::string finish();                         // call once at the end of the reply
    bool found() const { return found_; }
private:
    std::string raw_;       // everything received (for the fallback)
    std::string buf_;       // not yet emitted (before the marker)
    bool found_ = false;
    bool lead_strip_ = false;
    bool emitted_ = false;
};
