#pragma once
#include <string>
#include <vector>
#include <map>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstdio>

namespace zi {

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<Json> arr;
    std::map<std::string, Json> obj;

    Json() = default;
    static Json makeNull() { return Json(); }
    static Json makeBool(bool v) { Json j; j.type = Bool; j.b = v; return j; }
    static Json makeNum(double v) { Json j; j.type = Number; j.n = v; return j; }
    static Json makeStr(std::string v) { Json j; j.type = String; j.s = std::move(v); return j; }
    static Json makeArr() { Json j; j.type = Array; return j; }
    static Json makeObj() { Json j; j.type = Object; return j; }

    bool isNull() const { return type == Null; }
    bool isBool() const { return type == Bool; }
    bool isNum() const { return type == Number; }
    bool isStr() const { return type == String; }
    bool isArr() const { return type == Array; }
    bool isObj() const { return type == Object; }

    bool asBool(bool def = false) const { return type == Bool ? b : (type == Number ? n != 0.0 : def); }
    double asNum(double def = 0.0) const { return type == Number ? n : (type == Bool ? (b ? 1.0 : 0.0) : def); }
    int asInt(int def = 0) const { return type == Number ? static_cast<int>(std::llround(n)) : def; }
    const std::string& asStr() const { static const std::string empty; return type == String ? s : empty; }

    bool has(const std::string& k) const { return type == Object && obj.find(k) != obj.end(); }
    const Json& get(const std::string& k) const {
        static const Json nullVal;
        if (type != Object) return nullVal;
        auto it = obj.find(k);
        return it == obj.end() ? nullVal : it->second;
    }
    const Json& at(size_t i) const {
        static const Json nullVal;
        if (type != Array || i >= arr.size()) return nullVal;
        return arr[i];
    }
    void set(const std::string& k, Json v) { type = Object; obj[k] = std::move(v); }
    void push(Json v) { type = Array; arr.push_back(std::move(v)); }

    static void appendEscaped(std::string& out, const std::string& s) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
    }

    std::string dump() const {
        std::string out;
        dumpTo(out);
        return out;
    }

    void dumpTo(std::string& out) const {
        switch (type) {
            case Null: out += "null"; break;
            case Bool: out += (b ? "true" : "false"); break;
            case Number: {
                if (!std::isfinite(n)) { out += "0"; break; }
                double ip;
                if (std::modf(n, &ip) == 0.0 && std::fabs(n) < 9e15) {
                    out += std::to_string(static_cast<long long>(ip));
                } else {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "%.6g", n);
                    out += buf;
                }
                break;
            }
            case String: appendEscaped(out, s); break;
            case Array:
                out.push_back('[');
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (i) out.push_back(',');
                    arr[i].dumpTo(out);
                }
                out.push_back(']');
                break;
            case Object: {
                out.push_back('{');
                bool first = true;
                for (const auto& kv : obj) {
                    if (!first) out.push_back(',');
                    first = false;
                    appendEscaped(out, kv.first);
                    out.push_back(':');
                    kv.second.dumpTo(out);
                }
                out.push_back('}');
                break;
            }
        }
    }

    static Json parse(const std::string& input) {
        struct Parser {
            const std::string& in;
            size_t pos = 0;
            void ws() {
                while (pos < in.size() && (in[pos] == ' ' || in[pos] == '\t' || in[pos] == '\r' || in[pos] == '\n')) ++pos;
            }
            static void appendUtf8(std::string& out, unsigned cp) {
                if (cp < 0x80) out.push_back(static_cast<char>(cp));
                else if (cp < 0x800) {
                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }
            unsigned hex4() {
                unsigned v = 0;
                for (int i = 0; i < 4 && pos < in.size(); ++i, ++pos) {
                    char c = in[pos];
                    v <<= 4;
                    if (c >= '0' && c <= '9') v |= (c - '0');
                    else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
                    else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
                }
                return v;
            }
            std::string parseStr() {
                std::string out;
                if (pos >= in.size() || in[pos] != '"') return out;
                ++pos;
                while (pos < in.size()) {
                    char c = in[pos++];
                    if (c == '"') break;
                    if (c == '\\' && pos < in.size()) {
                        char e = in[pos++];
                        switch (e) {
                            case '"': out.push_back('"'); break;
                            case '\\': out.push_back('\\'); break;
                            case '/': out.push_back('/'); break;
                            case 'b': out.push_back('\b'); break;
                            case 'f': out.push_back('\f'); break;
                            case 'n': out.push_back('\n'); break;
                            case 'r': out.push_back('\r'); break;
                            case 't': out.push_back('\t'); break;
                            case 'u': {
                                unsigned cp = hex4();
                                if (cp >= 0xD800 && cp <= 0xDBFF && pos + 2 <= in.size() && in[pos] == '\\' && in[pos + 1] == 'u') {
                                    pos += 2;
                                    unsigned lo = hex4();
                                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                        cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                                    }
                                }
                                appendUtf8(out, cp);
                                break;
                            }
                            default: out.push_back(e); break;
                        }
                    } else {
                        out.push_back(c);
                    }
                }
                return out;
            }
            Json parseVal(int depth = 0) {
                if (depth > 64) return Json::makeNull();
                ws();
                if (pos >= in.size()) return Json::makeNull();
                char c = in[pos];
                if (c == '"') return Json::makeStr(parseStr());
                if (c == '{') {
                    ++pos;
                    Json j = Json::makeObj();
                    ws();
                    if (pos < in.size() && in[pos] == '}') { ++pos; return j; }
                    while (pos < in.size()) {
                        ws();
                        if (in[pos] != '"') break;
                        std::string k = parseStr();
                        ws();
                        if (pos < in.size() && in[pos] == ':') ++pos;
                        j.obj[std::move(k)] = parseVal(depth + 1);
                        ws();
                        if (pos < in.size() && in[pos] == ',') { ++pos; continue; }
                        if (pos < in.size() && in[pos] == '}') { ++pos; break; }
                        break;
                    }
                    return j;
                }
                if (c == '[') {
                    ++pos;
                    Json j = Json::makeArr();
                    ws();
                    if (pos < in.size() && in[pos] == ']') { ++pos; return j; }
                    while (pos < in.size()) {
                        j.arr.push_back(parseVal(depth + 1));
                        ws();
                        if (pos < in.size() && in[pos] == ',') { ++pos; continue; }
                        if (pos < in.size() && in[pos] == ']') { ++pos; break; }
                        break;
                    }
                    return j;
                }
                if (in.compare(pos, 4, "true") == 0) { pos += 4; return Json::makeBool(true); }
                if (in.compare(pos, 5, "false") == 0) { pos += 5; return Json::makeBool(false); }
                if (in.compare(pos, 4, "null") == 0) { pos += 4; return Json::makeNull(); }
                const char* start = in.c_str() + pos;
                char* end = nullptr;
                double num = std::strtod(start, &end);
                if (end && end != start) {
                    pos = static_cast<size_t>(end - in.c_str());
                    return Json::makeNum(num);
                }
                return Json::makeNull();
            }
        } p{ input, 0 };
        return p.parseVal();
    }
};

} // namespace zi
