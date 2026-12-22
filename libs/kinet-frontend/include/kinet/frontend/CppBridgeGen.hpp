#pragma once

#include "kinet/frontend/CHeaderParser.hpp"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::frontend {

struct CppParam {
    std::string cType{};
    std::string knType{};
    std::string name{};
};

struct CppMethod {
    std::string name{};
    std::string retCType{};
    std::string retKnType{};
    std::vector<CppParam> params{};
    bool isCtor = false;
};

struct CppClassDesc {
    std::string name{};
    std::vector<CppMethod> ctors{};
    std::vector<CppMethod> methods{};
};

struct CppBridgeOutput {
    std::string cppSource{};
    std::string kinetSource{};
    bool hasBindings = false;
};

class CppBridgeGen {
public:
    static std::vector<CppParam> parseParams(std::string_view paramsStr) {
        std::vector<CppParam> out;
        std::string pTrim = CHeaderParser::trim(paramsStr);
        if (pTrim.empty() || pTrim == "void") return out;

        size_t start = 0;
        int angle = 0;
        size_t idx = 0;
        for (size_t i = 0; i <= pTrim.size(); ++i) {
            if (i < pTrim.size()) {
                if (pTrim[i] == '<') ++angle;
                else if (pTrim[i] == '>' && angle > 0) --angle;
            }
            if (i == pTrim.size() || (pTrim[i] == ',' && angle == 0)) {
                std::string p = CHeaderParser::trim(pTrim.substr(start, i - start));
                start = i + 1;
                if (p.empty() || p == "...") continue;

                size_t pe = p.size();
                while (pe > 0 && std::isspace(static_cast<unsigned char>(p[pe - 1]))) --pe;
                size_t ps = pe;
                while (ps > 0 && (std::isalnum(static_cast<unsigned char>(p[ps - 1])) || p[ps - 1] == '_')) --ps;

                std::string pname = "arg" + std::to_string(idx);
                std::string ctype = p;
                if (ps < pe && ps > 0) {
                    const std::string last = p.substr(ps, pe - ps);
                    const bool isKw = last == "int" || last == "long" || last == "short" || last == "char" ||
                                      last == "unsigned" || last == "signed" || last == "void" || last == "bool" ||
                                      last == "float" || last == "double" || last == "size_t" ||
                                      last == "int32_t" || last == "uint32_t" || last == "int64_t" || last == "uint64_t";
                    if (!isKw) {
                        pname = last;
                        ctype = CHeaderParser::trim(p.substr(0, ps));
                    }
                }
                out.push_back(CppParam{
                    .cType = ctype,
                    .knType = CHeaderParser::mapCTypeToKinet(ctype),
                    .name = pname
                });
                ++idx;
            }
        }
        return out;
    }

    static CppBridgeOutput generateFromSource(std::string_view hppSrc,
                                              std::string_view headerInclude,
                                              std::string_view libName = "",
                                              std::string_view namespaceName = "",
                                              std::string_view freeHolderClass = "") {
        const std::string clean = CHeaderParser::stripCommentsAndPreproc(hppSrc);
        std::vector<CppClassDesc> classes;
        std::vector<CppMethod> freeFuncs;

        const size_t n = clean.size();
        for (size_t i = 0; i < n;) {
            while (i < n && std::isspace(static_cast<unsigned char>(clean[i]))) ++i;
            if (i >= n) break;

            if (clean.compare(i, 5, "class") == 0 && (i + 5 < n && std::isspace(static_cast<unsigned char>(clean[i + 5])))) {
                i += 5;
                while (i < n && std::isspace(static_cast<unsigned char>(clean[i]))) ++i;
                size_t ns = i;
                while (i < n && (std::isalnum(static_cast<unsigned char>(clean[i])) || clean[i] == '_')) ++i;
                std::string clsName = clean.substr(ns, i - ns);
                size_t brace = clean.find('{', i);
                if (brace == std::string::npos) break;
                int depth = 1;
                size_t j = brace + 1;
                while (j < n && depth > 0) {
                    if (clean[j] == '{') ++depth;
                    else if (clean[j] == '}') --depth;
                    ++j;
                }
                std::string body = clean.substr(brace + 1, (j > brace + 1) ? (j - brace - 2) : 0);
                i = j;
                if (i < n && clean[i] == ';') ++i;

                CppClassDesc desc;
                desc.name = clsName;
                bool isPublic = false;
                std::string cur;
                int innerDepth = 0;
                for (size_t k = 0; k < body.size(); ++k) {
                    const char c = body[k];
                    if (c == '{') { ++innerDepth; continue; }
                    if (c == '}') {
                        if (innerDepth > 0) --innerDepth;
                        if (innerDepth == 0) cur.clear();
                        continue;
                    }
                    if (innerDepth > 0) continue;
                    if (c == ':' && CHeaderParser::trim(cur) == "public") {
                        isPublic = true; cur.clear(); continue;
                    }
                    if (c == ':' && (CHeaderParser::trim(cur) == "private" || CHeaderParser::trim(cur) == "protected")) {
                        isPublic = false; cur.clear(); continue;
                    }
                    if (c == ';') {
                        std::string stmt = CHeaderParser::trim(cur);
                        cur.clear();
                        if (!isPublic || stmt.empty()) continue;
                        if (stmt.find('~') != std::string::npos) continue;
                        const size_t lp = stmt.find('(');
                        const size_t rp = stmt.rfind(')');
                        if (lp == std::string::npos || rp == std::string::npos || rp < lp) continue;
                        std::string before = CHeaderParser::trim(stmt.substr(0, lp));
                        std::string paramsStr = stmt.substr(lp + 1, rp - lp - 1);
                        if (before == clsName) {
                            CppMethod ctor;
                            ctor.name = clsName;
                            ctor.isCtor = true;
                            ctor.params = parseParams(paramsStr);
                            desc.ctors.push_back(std::move(ctor));
                        } else {
                            size_t pe = before.size();
                            while (pe > 0 && std::isspace(static_cast<unsigned char>(before[pe - 1]))) --pe;
                            size_t ps = pe;
                            while (ps > 0 && (std::isalnum(static_cast<unsigned char>(before[ps - 1])) || before[ps - 1] == '_')) --ps;
                            if (ps < pe && ps > 0) {
                                CppMethod m;
                                m.name = before.substr(ps, pe - ps);
                                m.retCType = CHeaderParser::trim(before.substr(0, ps));
                                m.retKnType = CHeaderParser::mapCTypeToKinet(m.retCType);
                                m.params = parseParams(paramsStr);
                                desc.methods.push_back(std::move(m));
                            }
                        }
                    } else {
                        cur.push_back(c);
                    }
                }
                if (desc.ctors.empty()) {
                    desc.ctors.push_back(CppMethod{.name = clsName, .isCtor = true});
                }
                classes.push_back(std::move(desc));
                continue;
            }
            ++i;
        }

        std::ostringstream cpp;
        cpp << "// Auto-generated by `kn bind`\n"
            << "#include \"" << headerInclude << "\"\n"
            << "#include <cstdint>\n\n"
            << "extern \"C\" {\n\n";

        std::ostringstream kn;
        kn << "// Auto-generated by `kn bind` / `kn cpp`\n";
        if (!namespaceName.empty()) {
            kn << "namespace " << namespaceName << ";\n";
        }
        kn << "\n";
        const std::string libClause = libName.empty() ? std::string{} : (" \"" + std::string(libName) + "\"");

        for (const auto& cls : classes) {
            const auto& ctor = cls.ctors.front();
            cpp << "void* " << cls.name << "_new(";
            for (size_t p = 0; p < ctor.params.size(); ++p) {
                if (p > 0) cpp << ", ";
                cpp << ctor.params[p].cType << " " << ctor.params[p].name;
            }
            cpp << ") {\n    return new " << cls.name << "(";
            for (size_t p = 0; p < ctor.params.size(); ++p) {
                if (p > 0) cpp << ", ";
                cpp << ctor.params[p].name;
            }
            cpp << ");\n}\n\n";
            cpp << "void " << cls.name << "_delete(void* self) {\n"
                << "    if (!self) return;\n"
                << "    delete static_cast<" << cls.name << "*>(self);\n}\n\n";

            for (const auto& m : cls.methods) {
                cpp << m.retCType << " " << cls.name << "_" << m.name << "(void* self";
                for (const auto& p : m.params) cpp << ", " << p.cType << " " << p.name;
                cpp << ") {\n"
                    << "    if (!self) return" << (m.retKnType != "none" ? " {}" : "") << ";\n    ";
                if (m.retKnType != "none") cpp << "return ";
                cpp << "static_cast<" << cls.name << "*>(self)->" << m.name << "(";
                for (size_t p = 0; p < m.params.size(); ++p) {
                    if (p > 0) cpp << ", ";
                    cpp << m.params[p].name;
                }
                cpp << ");\n}\n\n";
            }

            kn << "*no-gc\npublic scoped class " << cls.name << " {\n"
               << "    private field handle: RawPointer<ubyte> = null;\n\n";

            kn << "    private class-manage extern \"C\"" << libClause << " " << cls.name << "_new (RawPointer<ubyte>)";
            if (ctor.params.empty()) {
                kn << ";\n";
            } else {
                kn << " {\n";
                for (const auto& p : ctor.params) kn << "        -arg " << p.name << ": " << p.knType << ";\n";
                kn << "    }\n";
            }
            kn << "    private class-manage extern \"C\"" << libClause << " " << cls.name << "_delete {\n"
               << "        -arg self: RawPointer<ubyte>;\n    }\n";

            for (const auto& m : cls.methods) {
                kn << "    private class-manage extern \"C\"" << libClause << " " << cls.name << "_" << m.name;
                if (m.retKnType != "none") kn << " (" << m.retKnType << ")";
                kn << " {\n        -arg self: RawPointer<ubyte>;\n";
                for (const auto& p : m.params) kn << "        -arg " << p.name << ": " << p.knType << ";\n";
                kn << "    }\n";
            }

            kn << "\n    constructor {\n";
            for (const auto& p : ctor.params) kn << "        -arg " << p.name << ": " << p.knType << ";\n";
            if (ctor.params.empty()) {
                kn << "        handle = " << cls.name << "_new;\n";
            } else {
                kn << "        handle = " << cls.name << "_new <- ";
                for (size_t p = 0; p < ctor.params.size(); ++p) {
                    if (p > 0) kn << ", ";
                    kn << ctor.params[p].name;
                }
                kn << ";\n";
            }
            kn << "    }\n\n    destructor {\n"
               << "        if !handle.isNull {\n"
               << "            " << cls.name << "_delete <- handle;\n"
               << "            handle = null;\n"
               << "        }\n    }\n";

            for (const auto& m : cls.methods) {
                kn << "\n    public " << m.name;
                if (m.retKnType != "none") kn << " (" << m.retKnType << ")";
                kn << " {\n";
                for (const auto& p : m.params) kn << "        -arg " << p.name << ": " << p.knType << ";\n";
                kn << "        ";
                if (m.retKnType != "none") kn << "return ";
                kn << cls.name << "_" << m.name << " <- handle";
                for (const auto& p : m.params) kn << ", " << p.name;
                kn << ";\n    }\n";
            }
            kn << "}\n";
        }
        const auto cProtos = CHeaderParser::parse(hppSrc);
        if (!cProtos.empty()) {
            const std::string holder = freeHolderClass.empty() ? std::string("CppFunctions") : std::string(freeHolderClass);
            if (!classes.empty()) kn << "\n";
            kn << "*no-gc\npublic class " << holder << " {\n";
            for (const auto& proto : cProtos) {
                kn << "    public class-manage extern \"C\"" << libClause << " " << proto.name;
                if (proto.retType != "none") kn << " (" << proto.retType << ")";
                if (proto.paramTypes.empty()) {
                    kn << ";\n";
                } else {
                    kn << " {\n";
                    for (size_t pi = 0; pi < proto.paramTypes.size(); ++pi) {
                        kn << "        -arg arg" << pi << ": " << proto.paramTypes[pi] << ";\n";
                    }
                    kn << "    }\n";
                }
            }
            kn << "}\n";
        }
        (void)freeFuncs;
        cpp << "} // extern \"C\"\n";

        return CppBridgeOutput{
            .cppSource = cpp.str(),
            .kinetSource = kn.str(),
            .hasBindings = (!classes.empty() || !cProtos.empty())
        };
    }

    static bool writeBridgeFiles(const std::filesystem::path& hppPath,
                                 const std::filesystem::path& outDir,
                                 std::string_view libName,
                                 std::string& outErr,
                                 std::string_view namespaceName = "",
                                 std::string_view headerIncludeOverride = "") {
        std::ifstream ifs(hppPath);
        if (!ifs) {
            outErr = "Cannot open C++ header: " + hppPath.string();
            return false;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string hdrInc = headerIncludeOverride.empty()
            ? hppPath.filename().string()
            : std::string(headerIncludeOverride);
        const std::string stem = hppPath.stem().string();
        std::string holderName = stem;
        if (!holderName.empty()) {
            holderName[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(holderName[0])));
        }
        holderName += "Native";
        const auto res = generateFromSource(ss.str(), hdrInc, libName, namespaceName, holderName);
        if (!res.hasBindings) {
            return true;
        }
        std::filesystem::create_directories(outDir);
        {
            std::ofstream cppOut(outDir / (stem + "_bridge.cpp"));
            if (!cppOut) { outErr = "Cannot write bridge .cpp"; return false; }
            cppOut << res.cppSource;
        }
        {
            std::ofstream knOut(outDir / (stem + "_bridge.kn"));
            if (!knOut) { outErr = "Cannot write bridge .kn"; return false; }
            knOut << res.kinetSource;
        }
        return true;
    }
};

}
