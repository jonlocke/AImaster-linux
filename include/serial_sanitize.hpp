#pragma once
#include <string>

// ASCII-only sanitising for the serial console (strips ANSI, maps smart quotes
// and other common typography, spells out currency and degree symbols, and
// replaces any other non-ASCII byte with '?').
inline std::string sanitize_for_serial(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        unsigned char c = (unsigned char)in[i];
        if (c == 0x1B && i + 1 < in.size() && in[i+1] == '[') {
            i += 2;
            while (i < in.size()) {
                unsigned char d = (unsigned char)in[i];
                if ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z')) { i++; break; }
                i++;
            }
            continue;
        }

        // 2-byte UTF-8 (C2/C3 ...)
        if (c == 0xC2 && i + 1 < in.size()) {
            unsigned char t = (unsigned char)in[i + 1];
            // £
            if (t == 0xA3) { out += "GBP "; i += 2; continue; }
            // NBSP
            if (t == 0xA0) { out.push_back(' '); i += 2; continue; }
            // ° (and ºC / ºF, since º is often used as a degree sign)
            if (t == 0xB0 || t == 0xBA) {
                if (i + 2 < in.size()) {
                    char u = in[i + 2];
                    if (u == 'C' || u == 'c' || u == 'F' || u == 'f') {
                        out.push_back(' ');
                        out.push_back(u);
                        i += 3;
                        continue;
                    }
                }
                if (t == 0xB0) { out += " deg"; i += 2; continue; }
                // bare º is left to the generic '?' path below
            } else if (t == 0xB1) { out += "+/-"; i += 2; continue; } // ±
            else if (t == 0xBC) { out += "1/4"; i += 2; continue; }   // ¼
            else if (t == 0xBD) { out += "1/2"; i += 2; continue; }   // ½
            else if (t == 0xBE) { out += "3/4"; i += 2; continue; }   // ¾
            else if (t == 0xB7) { out.push_back('x'); i += 2; continue; } // ·
        }
        if (c == 0xC3 && i + 1 < in.size()) {
            unsigned char t = (unsigned char)in[i + 1];
            if (t == 0x97) { out.push_back('x'); i += 2; continue; } // ×
        }

        // 3-byte UTF-8 (E2 ...)
        if (c == 0xE2 && i + 2 < in.size()) {
            unsigned char t1 = (unsigned char)in[i + 1];
            unsigned char t2 = (unsigned char)in[i + 2];
            if (t1 == 0x80) {
                // U+2000-U+200A various spaces, U+202F narrow NBSP
                if ((t2 >= 0x80 && t2 <= 0x8A) || t2 == 0xAF) {
                    out.push_back(' '); i += 3; continue;
                }
                // hyphen / figure / en / em / horizontal bar
                if (t2 >= 0x90 && t2 <= 0x95) { out.push_back('-'); i += 3; continue; }
                // ‘ ’ 
                if (t2 == 0x98 || t2 == 0x99) { out.push_back('\''); i += 3; continue; }
                // “ ”
                if (t2 == 0x9C || t2 == 0x9D) { out.push_back('\"'); i += 3; continue; }
                // •
                if (t2 == 0xA2) { out.push_back('*'); i += 3; continue; }
                // …
                if (t2 == 0xA6) { out += "..."; i += 3; continue; }
            }
            // €
            if (t1 == 0x82 && t2 == 0xAC) { out += "EUR "; i += 3; continue; }
            // ℃ ℉
            if (t1 == 0x84 && t2 == 0x83) { out += " C"; i += 3; continue; }
            if (t1 == 0x84 && t2 == 0x89) { out += " F"; i += 3; continue; }
            // minus sign U+2212
            if (t1 == 0x88 && t2 == 0x92) { out.push_back('-'); i += 3; continue; }
        }

        if (c < 0x80) { out.push_back((char)c); i++; }
        else { out.push_back('?'); i++; }
    }
    return out;
}
