#include "bhv/config.hpp"
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>

namespace bhv {

namespace {

// Parser for the flat JSON object used by VM configs: string, number, boolean
// and null values. Anything malformed or nested is an error, not a guess.
class FlatJson {
public:
    explicit FlatJson(const std::string& s) : s_(s) {}

    std::map<std::string, std::string> parse() {
        std::map<std::string, std::string> out;
        expect('{');
        if (!accept('}')) {
            do {
                std::string key = string();
                expect(':');
                out[key] = value();
            } while (accept(','));
            expect('}');
        }
        ws();
        if (i_ != s_.size()) fail("unexpected data after the closing brace");
        return out;
    }

private:
    [[noreturn]] void fail(const std::string& why) const {
        size_t line = 1;
        for (size_t k = 0; k < i_ && k < s_.size(); ++k) line += s_[k] == '\n';
        throw std::runtime_error("[BHV Config] Line " + std::to_string(line) + ": " + why);
    }
    void ws() { while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_; }
    bool accept(char c) {
        ws();
        if (i_ < s_.size() && s_[i_] == c) { ++i_; return true; }
        return false;
    }
    void expect(char c) { if (!accept(c)) fail(std::string("expected '") + c + "'"); }
    std::string string() {
        expect('"');
        std::string out;
        while (i_ < s_.size() && s_[i_] != '"') {
            char c = s_[i_++];
            if (c != '\\') { out += c; continue; }
            if (i_ >= s_.size()) break;
            switch (char e = s_[i_++]) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case '"': case '\\': case '/': out += e; break;
                default: fail("unsupported escape sequence");
            }
        }
        if (i_ >= s_.size()) fail("unterminated string");
        ++i_;
        return out;
    }
    std::string value() {
        ws();
        if (i_ < s_.size() && s_[i_] == '"') return string();
        size_t start = i_;
        while (i_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_])) || s_[i_] == '-' || s_[i_] == '.')) ++i_;
        if (i_ == start) fail("expected a string, number or boolean");
        std::string v = s_.substr(start, i_ - start);
        return v == "null" ? "" : v;
    }

    const std::string& s_;
    size_t i_ = 0;
};

uint64_t number(const std::string& key, const std::string& v, uint64_t max) {
    size_t used = 0;
    uint64_t n = 0;
    try {
        if (!v.empty() && std::isdigit(static_cast<unsigned char>(v[0]))) n = std::stoull(v, &used);
    } catch (const std::exception&) {
        used = 0;
    }
    if (used == 0 || used != v.size() || n > max)
        throw std::runtime_error("[BHV Config] \"" + key + "\" is not a valid number: " + v);
    return n;
}

bool boolean(const std::string& key, const std::string& v) {
    if (v == "true" || v == "1") return true;
    if (v == "false" || v == "0" || v.empty()) return false;
    throw std::runtime_error("[BHV Config] \"" + key + "\" must be true or false");
}
}

IrqchipMode parse_irqchip(const std::string& s) {
    if (s == "auto" || s.empty()) return IrqchipMode::Auto;
    if (s == "kernel") return IrqchipMode::Kernel;
    if (s == "soft") return IrqchipMode::Soft;
    throw std::runtime_error("[BHV Config] irqchip must be auto, kernel or soft");
}

VmConfig VmConfig::parse_json(const std::string& text) {
    VmConfig cfg{};
    for (const auto& [k, v] : FlatJson(text).parse()) {
        if (k == "name") cfg.name = v;
        else if (k == "cpus") cfg.cpus = static_cast<uint32_t>(number(k, v, 255));
        else if (k == "ram_mb") cfg.ram_mb = number(k, v, 1u << 24);
        else if (k == "kernel") cfg.kernel = v;
        else if (k == "initrd") cfg.initrd = v;
        else if (k == "disk") cfg.disk = v;
        else if (k == "cmdline") cfg.cmdline = v;
        else if (k == "dump_dtb") cfg.dump_dtb = v;
        else if (k == "tty") cfg.tty = v;
        else if (k == "save_state") cfg.save_state = v;
        else if (k == "save_after_ms") cfg.save_after_ms = static_cast<uint32_t>(number(k, v, 0xFFFFFFFF));
        else if (k == "load_state") cfg.load_state = v;
        else if (k == "screenshot") cfg.screenshot = v;
        else if (k == "gdb_port") cfg.gdb_port = static_cast<uint16_t>(number(k, v, 65535));
        else if (k == "gui") cfg.gui = boolean(k, v);
        else if (k == "net") cfg.net = boolean(k, v);
        else if (k == "net_host_loopback") cfg.net_host_loopback = boolean(k, v);
        else if (k == "irqchip") cfg.irqchip = parse_irqchip(v);
        else throw std::runtime_error("[BHV Config] Unknown key \"" + k + "\"");
    }
    return cfg;
}

VmConfig VmConfig::load_from_json(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("[BHV Config] Cannot open JSON config file: " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return parse_json(ss.str());
}

}
