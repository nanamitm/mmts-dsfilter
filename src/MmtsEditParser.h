#pragma once
#include <charconv>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace MmtsEdit {
struct Segment { long long startMs{-1}, endMs{-1}; };
struct Document { long long version{0}, sourceSize{-1}; std::vector<Segment> timeline; };

// Bounded JSON reader for the edit schema. Unknown values are skipped as JSON,
// so keys inside strings or nested metadata cannot become timeline entries.
class Reader {
public:
    explicit Reader(std::string_view text) : text(text) {
        if (text.substr(0, 3) == "\xef\xbb\xbf") pos = 3;
    }
    bool End() { Space(); return pos == text.size(); }
    template<class Field> bool Object(Field field) {
        if (++depth > 32 || !Take('{')) return false;
        if (Take('}')) { --depth; return true; }
        do {
            std::string key;
            if (!String(key) || !Take(':') || !field(key)) return false;
            if (Take('}')) { --depth; return true; }
        } while (Take(','));
        return false;
    }
    template<class Item> bool Array(Item item) {
        if (++depth > 32 || !Take('[')) return false;
        if (Take(']')) { --depth; return true; }
        do {
            if (!item()) return false;
            if (Take(']')) { --depth; return true; }
        } while (Take(','));
        return false;
    }
    bool Integer(long long& value) {
        std::string_view number;
        if (!Number(number)) return false;
        const auto result = std::from_chars(number.data(), number.data() + number.size(), value);
        return result.ec == std::errc{} && result.ptr == number.data() + number.size();
    }
    bool Skip() {
        Space();
        if (pos == text.size()) return false;
        switch (text[pos]) {
        case '{': return Object([&](const auto&) { return Skip(); });
        case '[': return Array([&] { return Skip(); });
        case '"': { std::string ignored; return String(ignored); }
        case 't': return Literal("true");
        case 'f': return Literal("false");
        case 'n': return Literal("null");
        default: { std::string_view ignored; return Number(ignored); }
        }
    }
private:
    void Space() { while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) ++pos; }
    bool Take(char c) { Space(); if (pos == text.size() || text[pos] != c) return false; ++pos; return true; }
    bool Literal(std::string_view value) {
        if (text.substr(pos, value.size()) != value) return false;
        pos += value.size(); return true;
    }
    bool Digit() const { return pos < text.size() && text[pos] >= '0' && text[pos] <= '9'; }
    bool Number(std::string_view& value) {
        Space(); const size_t begin = pos;
        if (pos < text.size() && text[pos] == '-') ++pos;
        if (!Digit()) return false;
        if (text[pos] == '0') ++pos;
        else while (Digit()) ++pos;
        if (pos < text.size() && text[pos] == '.') {
            ++pos; if (!Digit()) return false; while (Digit()) ++pos;
        }
        if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
            ++pos;
            if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) ++pos;
            if (!Digit()) return false; while (Digit()) ++pos;
        }
        value = text.substr(begin, pos - begin); return true;
    }
    bool String(std::string& value) {
        if (!Take('"')) return false;
        while (pos < text.size()) {
            const unsigned char c = static_cast<unsigned char>(text[pos++]);
            if (c == '"') return true;
            if (c < 0x20) return false;
            if (c != '\\') { value += static_cast<char>(c); continue; }
            if (pos == text.size()) return false;
            const char escaped = text[pos++];
            if (escaped == 'u') {
                unsigned code = 0;
                for (int i = 0; i < 4; ++i) {
                    if (pos == text.size()) return false;
                    const char hex = text[pos++];
                    const int digit = hex >= '0' && hex <= '9' ? hex - '0' :
                        hex >= 'a' && hex <= 'f' ? hex - 'a' + 10 :
                        hex >= 'A' && hex <= 'F' ? hex - 'A' + 10 : -1;
                    if (digit < 0) return false;
                    code = code * 16 + digit;
                }
                // Only ASCII schema keys are interpreted; non-ASCII keys and
                // string values are otherwise opaque to this reader.
                value += code <= 0x7f ? static_cast<char>(code) : '\x80';
            } else {
                switch (escaped) {
                case '"': case '\\': case '/': value += escaped; break;
                case 'b': value += '\b'; break;
                case 'f': value += '\f'; break;
                case 'n': value += '\n'; break;
                case 'r': value += '\r'; break;
                case 't': value += '\t'; break;
                default: return false;
                }
            }
        }
        return false;
    }
    std::string_view text;
    size_t pos{0};
    unsigned depth{0};
};

inline bool Parse(std::string_view text, Document& output) {
    Reader reader(text);
    Document parsed;
    bool version = false, size = false, timeline = false;
    const bool valid = reader.Object([&](const std::string& key) {
        if (key == "version") { if (version) return false; version = true; return reader.Integer(parsed.version); }
        if (key == "sourceSize") { if (size) return false; size = true; return reader.Integer(parsed.sourceSize); }
        if (key != "timeline") return reader.Skip();
        if (timeline) return false;
        timeline = true;
        return reader.Array([&] {
            Segment segment;
            bool start = false, end = false;
            if (!reader.Object([&](const std::string& field) {
                if (field == "sourceStartMs") { if (start) return false; start = true; return reader.Integer(segment.startMs); }
                if (field == "sourceEndMs") { if (end) return false; end = true; return reader.Integer(segment.endMs); }
                return reader.Skip();
            })) return false;
            // An entry that exists but does not describe a cut would silently
            // play a different edit than the one the file names. Reject the
            // document instead, the way any other schema violation is.
            if (!start || !end) return false;
            parsed.timeline.push_back(segment);
            return true;
        });
    });
    if (!valid || !reader.End() || !version || !size || !timeline) return false;
    output = std::move(parsed);
    return true;
}
} // namespace MmtsEdit
