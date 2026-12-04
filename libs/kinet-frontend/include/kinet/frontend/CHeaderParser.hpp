#pragma once

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::frontend {

struct CFuncProto {
    std::string name{};
    std::string retType{};
    std::vector<std::string> paramTypes{};
};

class CHeaderParser {
public:
    static std::string trim(std::string_view sv) {
        size_t s = 0;
        while (s < sv.size() && std::isspace(static_cast<unsigned char>(sv[s]))) ++s;
        size_t e = sv.size();
        while (e > s && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
        return std::string(sv.substr(s, e - s));
    }

    static std::string stripCommentsAndPreproc(std::string_view src) {
        std::string out;
        out.reserve(src.size());
        const size_t n = src.size();
        for (size_t i = 0; i < n; ++i) {
            if (src[i] == '/' && i + 1 < n && src[i + 1] == '/') {
                while (i < n && src[i] != '\n') ++i;
                out.push_back('\n');
            } else if (src[i] == '/' && i + 1 < n && src[i + 1] == '*') {
                i += 2;
                while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
                ++i;
                out.push_back(' ');
            } else if (src[i] == '#' && (i == 0 || src[i - 1] == '\n' || out.empty() || out.back() == '\n')) {
                while (i < n) {
                    if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') { i += 2; continue; }
                    if (src[i] == '\n') break;
                    ++i;
                }
                out.push_back('\n');
            } else {
                out.push_back(src[i]);
            }
        }
        return out;
    }

    static std::string mapCTypeToKinet(std::string_view raw) {
        std::string s = trim(raw);
        // Count pointer stars
        int stars = 0;
        while (!s.empty() && s.back() == '*') {
            ++stars;
            s.pop_back();
            s = trim(s);
        }
        // Tokenize base words, dropping qualifiers
        std::vector<std::string> words;
        for (size_t i = 0; i < s.size();) {
            if (std::isspace(static_cast<unsigned char>(s[i]))) { ++i; continue; }
            size_t j = i;
            while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) ++j;
            if (j == i) { ++i; continue; }
            std::string w = s.substr(i, j - i);
            i = j;
            if (w == "const" || w == "volatile" || w == "restrict" || w == "__restrict" ||
                w == "static" || w == "inline" || w == "extern" || w == "struct" || w == "enum") {
                continue;
            }
            words.push_back(std::move(w));
        }
        std::string base;
        for (size_t i = 0; i < words.size(); ++i) {
            if (i > 0) base.push_back(' ');
            base += words[i];
        }

        if (stars == 1 && base == "char") return "string";

        auto mapBase = [&](const std::string& b) -> std::string {
            if (b == "void") return "none";
            if (b == "bool" || b == "_Bool") return "bool";
            if (b == "char" || b == "signed char" || b == "int8_t") return "byte";
            if (b == "unsigned char" || b == "uint8_t") return "ubyte";
            if (b == "short" || b == "short int" || b == "signed short" || b == "int16_t") return "short";
            if (b == "unsigned short" || b == "unsigned short int" || b == "uint16_t") return "ushort";
            if (b == "int" || b == "signed" || b == "signed int" || b == "int32_t") return "int";
            if (b == "unsigned" || b == "unsigned int" || b == "uint32_t") return "uint";
            if (b == "long" || b == "long int" || b == "long long" || b == "long long int" ||
                b == "signed long" || b == "signed long long" || b == "int64_t" ||
                b == "ssize_t" || b == "ptrdiff_t" || b == "intptr_t") return "long";
            if (b == "unsigned long" || b == "unsigned long int" || b == "unsigned long long" ||
                b == "unsigned long long int" || b == "uint64_t" || b == "size_t" || b == "uintptr_t") return "ulong";
            if (b == "float") return "float";
            if (b == "double" || b == "long double") return "double";
            return "ubyte";
        };

        std::string res = mapBase(base);
        if (stars > 0 && res == "none") res = "ubyte";
        for (int k = 0; k < stars; ++k) {
            res = "RawPointer<" + res + ">";
        }
        return res;
    }

    static std::vector<CFuncProto> parse(std::string_view src) {
        const std::string clean = stripCommentsAndPreproc(src);
        std::vector<CFuncProto> out;

        // Collect top-level ';' statements, skipping '{ ... }' bodies (except extern "C" { ... })
        std::vector<std::string> decls;
        std::string cur;
        int braceDepth = 0;
        std::vector<bool> externBlockStack;
        for (size_t i = 0; i < clean.size(); ++i) {
            const char c = clean[i];
            if (c == '{') {
                const std::string t = trim(cur);
                const bool isExtC = (t.find("extern") != std::string::npos && t.find("\"C\"") != std::string::npos);
                externBlockStack.push_back(isExtC);
                if (isExtC) {
                    cur.clear();
                    continue;
                }
                ++braceDepth;
                continue;
            }
            if (c == '}') {
                if (!externBlockStack.empty() && externBlockStack.back()) {
                    externBlockStack.pop_back();
                    cur.clear();
                    continue;
                }
                if (!externBlockStack.empty()) externBlockStack.pop_back();
                if (braceDepth > 0) --braceDepth;
                if (braceDepth == 0) cur.clear();
                continue;
            }
            if (braceDepth > 0) continue;
            if (c == ';') {
                std::string d = trim(cur);
                if (!d.empty()) decls.push_back(std::move(d));
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }

        for (const auto& d : decls) {
            if (d.rfind("typedef", 0) == 0) continue;
            const size_t lp = d.find('(');
            const size_t rp = d.rfind(')');
            if (lp == std::string::npos || rp == std::string::npos || rp < lp) continue;

            std::string before = trim(d.substr(0, lp));
            // Extract function name (last identifier in `before`)
            size_t endId = before.size();
            while (endId > 0 && std::isspace(static_cast<unsigned char>(before[endId - 1]))) --endId;
            size_t startId = endId;
            while (startId > 0 && (std::isalnum(static_cast<unsigned char>(before[startId - 1])) || before[startId - 1] == '_')) {
                --startId;
            }
            if (startId == endId) continue;
            std::string fnName = before.substr(startId, endId - startId);
            std::string retTypeStr = trim(before.substr(0, startId));
            if (retTypeStr.empty()) continue;

            CFuncProto proto;
            proto.name = std::move(fnName);
            proto.retType = mapCTypeToKinet(retTypeStr);

            std::string paramsStr = trim(d.substr(lp + 1, rp - lp - 1));
            if (!paramsStr.empty() && paramsStr != "void") {
                size_t pStart = 0;
                int angle = 0;
                for (size_t i = 0; i <= paramsStr.size(); ++i) {
                    if (i < paramsStr.size()) {
                        if (paramsStr[i] == '<') ++angle;
                        else if (paramsStr[i] == '>' && angle > 0) --angle;
                    }
                    if (i == paramsStr.size() || (paramsStr[i] == ',' && angle == 0)) {
                        std::string p = trim(paramsStr.substr(pStart, i - pStart));
                        pStart = i + 1;
                        if (p.empty() || p == "...") continue;
                        // Strip optional trailing param name if not a type keyword/star
                        size_t pe = p.size();
                        while (pe > 0 && std::isspace(static_cast<unsigned char>(p[pe - 1]))) --pe;
                        size_t ps = pe;
                        while (ps > 0 && (std::isalnum(static_cast<unsigned char>(p[ps - 1])) || p[ps - 1] == '_')) --ps;
                        if (ps < pe && ps > 0) {
                            const std::string last = p.substr(ps, pe - ps);
                            const bool isTypeKw =
                                last == "int" || last == "long" || last == "short" || last == "char" ||
                                last == "unsigned" || last == "signed" || last == "void" || last == "bool" ||
                                last == "_Bool" || last == "float" || last == "double" ||
                                last == "size_t" || last == "ssize_t" || last == "intptr_t" || last == "uintptr_t" ||
                                last == "int8_t" || last == "uint8_t" || last == "int16_t" || last == "uint16_t" ||
                                last == "int32_t" || last == "uint32_t" || last == "int64_t" || last == "uint64_t";
                            if (!isTypeKw) {
                                p = trim(p.substr(0, ps));
                            }
                        }
                        proto.paramTypes.push_back(mapCTypeToKinet(p));
                    }
                }
            }
            out.push_back(std::move(proto));
        }

        return out;
    }
};

} // namespace kinet::frontend
