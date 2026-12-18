// Dumps what the TOML subset parser read from a file, as JSON, for the differential oracle
// (scripts/fuzz/check-toml-subset.py).
//   {"errors": N, "entries": [{"section": "...", "key": "...", "type": "...", "value": ...}]}

#include "toml_subset.hpp"

#include <charconv>
#include <cstdio>
#include <fstream>
#include <print>
#include <string>

namespace {

std::string json_string(std::string_view s) {
    std::string out = "\"";
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20 || c == 0x7f) {
            out += std::format("\\u{:04x}", c);
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::println(stderr, "usage: mpvx_toml_dump FILE");
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    const std::string data{std::istreambuf_iterator<char>(in), {}};
    namespace ts = mpvx::toml_subset;
    ts::Scratch sc;
    std::vector<mpvx::ConfigProblem> problems;
    std::string entries;
    ts::parse(data, sc, [&](const ts::Entry& e) {
        if (!entries.empty()) entries += ",";
        entries += std::format("{{\"section\":{},\"key\":{},", json_string(e.section), json_string(e.key));
        if (const bool* b = std::get_if<bool>(&e.value)) {
            entries += std::format("\"type\":\"bool\",\"value\":{}}}", *b ? "true" : "false");
        } else if (const int64_t* i = std::get_if<int64_t>(&e.value)) {
            entries += std::format("\"type\":\"int\",\"value\":{}}}", *i);
        } else if (const double* d = std::get_if<double>(&e.value)) {
            char buf[64];
            const auto r = std::to_chars(buf, buf + sizeof buf, *d);
            entries += std::format("\"type\":\"float\",\"value\":\"{}\"}}", std::string_view(buf, r.ptr));
        } else if (const auto* s = std::get_if<ts::StrRef>(&e.value)) {
            entries += std::format("\"type\":\"str\",\"value\":{}}}", json_string(sc.str(*s)));
        } else {
            const auto& l = std::get<ts::StrList>(e.value);
            entries += "\"type\":\"array\",\"value\":[";
            for (uint32_t k = 0; k < l.count; ++k) entries += (k ? "," : "") + json_string(sc.item(l, k));
            entries += "]}";
        }
    }, problems);
    std::println("{{\"errors\":{},\"entries\":[{}]}}", problems.size(), entries);
    return 0;
}
