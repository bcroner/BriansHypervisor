#include "bhv/config.hpp"
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <cctype>

namespace bhv {

namespace {
std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) a++;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
    return s.substr(a, b - a);
}

bool extract_raw_value(const std::string& json, const std::string& key, std::string& out_val) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) pos++;
    if (pos >= json.size()) return false;

    if (json[pos] == '"') {
        size_t end = pos + 1;
        while (end < json.size()) {
            if (json[end] == '"' && json[end - 1] != '\\') break;
            end++;
        }
        out_val = json.substr(pos + 1, end - (pos + 1));
        return true;
    }

    size_t end = pos;
    while (end < json.size() && json[end] != ',' && json[end] != '}' && json[end] != '\n' && json[end] != '\r') {
        end++;
    }
    out_val = trim(json.substr(pos, end - pos));
    return true;
}
}

VmConfig VmConfig::load_from_json(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        throw std::runtime_error("[BHV Config] Cannot open JSON config file: " + path);
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string json = ss.str();

    VmConfig cfg{};
    std::string v;
    if (extract_raw_value(json, "name", v)) cfg.name = v;
    if (extract_raw_value(json, "cpus", v)) cfg.cpus = static_cast<uint32_t>(std::stoul(v));
    if (extract_raw_value(json, "ram_mb", v)) cfg.ram_mb = std::stoull(v);
    if (extract_raw_value(json, "kernel", v)) cfg.kernel = v;
    if (extract_raw_value(json, "initrd", v)) cfg.initrd = v;
    if (extract_raw_value(json, "disk", v)) cfg.disk = v;
    if (extract_raw_value(json, "cmdline", v)) cfg.cmdline = v;
    if (extract_raw_value(json, "dump_dtb", v)) cfg.dump_dtb = v;
    if (extract_raw_value(json, "save_state", v)) cfg.save_state = v;
    if (extract_raw_value(json, "load_state", v)) cfg.load_state = v;
    if (extract_raw_value(json, "gdb_port", v)) cfg.gdb_port = static_cast<uint16_t>(std::stoul(v));
    if (extract_raw_value(json, "gui", v)) cfg.gui = (v == "true" || v == "1");
    if (extract_raw_value(json, "net", v)) cfg.net = (v == "true" || v == "1");
    return cfg;
}

}
