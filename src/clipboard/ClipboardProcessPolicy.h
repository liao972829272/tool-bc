#pragma once
#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace tools3000::clipboard::process_policy {
inline std::string toLowerAscii(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

inline std::string trimAscii(std::string_view sv) {
    size_t s = 0;
    while (s < sv.size() && std::isspace(static_cast<unsigned char>(sv[s]))) ++s;
    size_t e = sv.size();
    while (e > s && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
    return std::string(sv.substr(s, e - s));
}

inline bool isExcludedProcessName(std::string_view processExeName, std::string_view excludedAppsCsv) {
    const std::string procLow = toLowerAscii(trimAscii(processExeName));
    if (procLow.empty()) return false;

    size_t pos = 0;
    while (pos <= excludedAppsCsv.size()) {
        const size_t sep = excludedAppsCsv.find_first_of(",;\n\r", pos);
        const std::string_view token = (sep == std::string_view::npos)
            ? excludedAppsCsv.substr(pos)
            : excludedAppsCsv.substr(pos, sep - pos);
        const std::string pat = toLowerAscii(trimAscii(token));
        if (!pat.empty()) {
            if (procLow == pat) return true;
            // 支持不写 .exe 后缀（如 "Bitwarden" 匹配 "bitwarden.exe"）
            if (pat.find('.') == std::string::npos && procLow == (pat + ".exe")) return true;
        }
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
    }
    return false;
}

}  // namespace tools3000::clipboard::process_policy
