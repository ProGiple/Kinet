#pragma once

#include "kinet/core/PropsConfig.hpp"
#include "kinet/core/Target.hpp"
#include "kinet/frontend/Ast.hpp"
#include "kinet/frontend/AstCloner.hpp"
#include "kinet/frontend/Lexer.hpp"
#include "kinet/frontend/Parser.hpp"
#include "kinet/ir/Compiler.hpp"
#include "kinet/sema/TypeChecker.hpp"
#include "kinet/vm/Vm.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace kinet::vm {

struct PropsExecOptions {
    core::TargetSpec target = core::TargetSpec::host();
    size_t initialGcThreshold = 128;
};

namespace props_detail {

inline bool isKnownScalarStringProp(std::string_view n) noexcept {
    return n == "name" || n == "version" || n == "kinetVersion" ||
           n == "entry" || n == "output" || n == "target" || n == "sysroot";
}

inline bool isKnownScalarBoolProp(std::string_view n) noexcept {
    return n == "checkInfiniteLoops" || n == "strictWarnings" ||
           n == "warningsAsErrors" || n == "strictUnknownMarks" || n == "noGcLint";
}

inline bool isKnownScalarIntProp(std::string_view n) noexcept {
    return n == "maxStructuresPerFile" || n == "optLevel" || n == "gcThreshold";
}

inline bool isKnownEnumOrStringProp(std::string_view n) noexcept {
    return n == "kind" || n == "targetMode";
}

inline bool isKnownListProp(std::string_view n) noexcept {
    return n == "depends" || n == "shade" || n == "compileOnly" ||
           n == "runtimeOnly" || n == "testDepends" || n == "plugins" ||
           n == "repositories" || n == "resources" || n == "nativeLibs" ||
           n == "targets";
}

inline bool isKnownProp(std::string_view n) noexcept {
    return isKnownScalarStringProp(n) || isKnownScalarBoolProp(n) ||
           isKnownScalarIntProp(n) || isKnownEnumOrStringProp(n) ||
           isKnownListProp(n);
}

inline bool isStaticDescriptorName(std::string_view n) noexcept {
    return n == "Dependency" || n == "Plugin" || n == "Repository" || n == "NativeLib";
}

inline bool isStaticEnumOwner(std::string_view n) noexcept {
    return n == "TargetMode" || n == "ProjectKind" || n == "DependencyScope";
}

inline bool isStaticExpr(const frontend::Expr* expr) {
    if (!expr) return true;
    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr->node)) {
        (void)lit;
        return true;
    }
    if (const auto* un = std::get_if<frontend::UnaryExpr>(&expr->node)) {
        return (un->op == frontend::TokenKind::Minus || un->op == frontend::TokenKind::Plus) &&
               isStaticExpr(un->operand.get());
    }
    if (const auto* grp = std::get_if<frontend::GroupingExpr>(&expr->node)) {
        return isStaticExpr(grp->inner.get());
    }
    if (const auto* arr = std::get_if<frontend::ArrayLiteralExpr>(&expr->node)) {
        for (const auto& el : arr->elements) {
            if (!isStaticExpr(el.get())) return false;
        }
        return true;
    }
    if (const auto* mem = std::get_if<frontend::MemberExpr>(&expr->node)) {
        if (const auto* id = std::get_if<frontend::IdentExpr>(&mem->object->node)) {
            return isStaticEnumOwner(id->name);
        }
        return false;
    }
    if (const auto* ne = std::get_if<frontend::NewExpr>(&expr->node)) {
        if (!isStaticDescriptorName(ne->type.name)) return false;
        for (const auto& fi : ne->fieldInits) {
            if (!isStaticExpr(fi.value.get())) return false;
        }
        return true;
    }
    if (const auto* call = std::get_if<frontend::CallExpr>(&expr->node)) {
        if (const auto* ne = std::get_if<frontend::NewExpr>(&call->callee->node)) {
            if (!isStaticDescriptorName(ne->type.name)) return false;
            for (const auto& fi : ne->fieldInits) {
                if (!isStaticExpr(fi.value.get())) return false;
            }
            for (const auto& a : call->args) {
                if (!isStaticExpr(a.value.get())) return false;
            }
            return true;
        }
        return false;
    }
    return false;
}

inline bool hasDynamicPropsCode(const frontend::ClassDecl& cls) {
    if (!cls.fields.empty() || !cls.enumEntries.empty() || !cls.inheritances.empty()) {
        return true;
    }
    for (const auto& m : cls.methods) {
        if (!m.isProp) return true; // helper method inside props
        if (!isKnownProp(m.name)) continue;
        if (!m.body) continue;
        const auto* blk = std::get_if<frontend::BlockStmt>(&m.body->node);
        if (!blk) return true;
        for (const auto& st : blk->statements) {
            if (!st) continue;
            if (const auto* vd = std::get_if<frontend::VarDeclStmt>(&st->node)) {
                if (!isStaticExpr(vd->initializer.get())) return true;
                continue;
            }
            if (const auto* ret = std::get_if<frontend::ReturnStmt>(&st->node)) {
                for (const auto& rv : ret->values) {
                    if (!isStaticExpr(rv.get())) return true;
                }
                continue;
            }
            if (const auto* es = std::get_if<frontend::ExprStmt>(&st->node)) {
                if (const auto* bin = std::get_if<frontend::BinaryExpr>(&es->expr->node);
                    bin && bin->op == frontend::TokenKind::Assign) {
                    if (!isStaticExpr(bin->right.get())) return true;
                    continue;
                }
                if (const auto* call = std::get_if<frontend::CallExpr>(&es->expr->node)) {
                    if (isKnownListProp(m.name)) {
                        for (const auto& a : call->args) {
                            if (!isStaticExpr(a.value.get())) return true;
                        }
                        continue;
                    }
                    return true;
                }
                return true;
            }
            // Any control flow (if, for, while, do, when, try, etc.) is dynamic Kinet code.
            return true;
        }
    }
    return false;
}

inline std::string toUpperAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

inline std::string toLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline core::DependencyScope parseScopeName(std::string_view sv, core::DependencyScope defScope) {
    const std::string w = toUpperAscii(std::string(sv));
    if (w == "SHADE") return core::DependencyScope::Shade;
    if (w == "COMPILE_ONLY" || w == "COMPILEONLY") return core::DependencyScope::CompileOnly;
    if (w == "RUNTIME_ONLY" || w == "RUNTIMEONLY") return core::DependencyScope::RuntimeOnly;
    if (w == "TEST") return core::DependencyScope::Test;
    if (w == "PLUGIN") return core::DependencyScope::Plugin;
    if (w == "COMPILE") return core::DependencyScope::Compile;
    return defScope;
}

inline core::DependencyScope defaultScopeForProp(std::string_view name) {
    if (name == "shade") return core::DependencyScope::Shade;
    if (name == "compileOnly") return core::DependencyScope::CompileOnly;
    if (name == "runtimeOnly") return core::DependencyScope::RuntimeOnly;
    if (name == "testDepends") return core::DependencyScope::Test;
    if (name == "plugins") return core::DependencyScope::Plugin;
    return core::DependencyScope::Compile;
}

inline void pushDepEntry(core::ProjectProps& props, const core::DependencyEntry& e) {
    props.dependencyEntries.push_back(e);
    switch (e.scope) {
        case core::DependencyScope::Shade:       props.shade.push_back(e.path); break;
        case core::DependencyScope::CompileOnly: props.compileOnly.push_back(e.path); break;
        case core::DependencyScope::RuntimeOnly: props.runtimeOnly.push_back(e.path); break;
        case core::DependencyScope::Test:        props.testDepends.push_back(e.path); break;
        case core::DependencyScope::Plugin:      props.plugins.push_back(e.path); break;
        case core::DependencyScope::Compile:     props.depends.push_back(e.path); break;
    }
}

inline std::vector<std::string> splitPipeFields(std::string_view s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t pos = s.find('\x1f', start);
        if (pos == std::string_view::npos) {
            out.emplace_back(s.substr(start));
            break;
        }
        out.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

inline std::string_view inferDefaultPropReturnType(std::string_view propName) {
    if (isKnownScalarStringProp(propName)) return "string";
    if (isKnownScalarBoolProp(propName)) return "bool";
    if (isKnownScalarIntProp(propName)) return "int";
    if (isKnownEnumOrStringProp(propName)) return "any";
    return "";
}

inline std::string inferListPropTypeFromBody(const frontend::MethodDecl& m) {
    if (!m.returnTypes.empty()) {
        const auto& rt = m.returnTypes.front();
        if (rt.isArray) return std::string(rt.name) + "[]";
        return std::string(rt.name);
    }
    // Lightweight AST hint scan for common unannotated return-style list props.
    auto inferExpr = [&](auto& self, const frontend::Expr* e) -> std::string {
        if (!e) return "";
        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&e->node)) {
            if (lit->kind == frontend::TokenKind::StringLiteral) return "string";
        }
        if (const auto* arr = std::get_if<frontend::ArrayLiteralExpr>(&e->node)) {
            if (!arr->elements.empty()) {
                const std::string elem = self(self, arr->elements.front().get());
                if (!elem.empty()) return elem + "[]";
            }
            return "string[]";
        }
        if (const auto* ne = std::get_if<frontend::NewExpr>(&e->node)) {
            return std::string(ne->type.name);
        }
        if (const auto* call = std::get_if<frontend::CallExpr>(&e->node)) {
            if (const auto* ne = std::get_if<frontend::NewExpr>(&call->callee->node)) {
                return std::string(ne->type.name);
            }
        }
        if (const auto* grp = std::get_if<frontend::GroupingExpr>(&e->node)) {
            return self(self, grp->inner.get());
        }
        return "";
    };
    std::string hint;
    auto scanStmt = [&](auto& self, const frontend::Stmt* s) -> void {
        if (!s || !hint.empty()) return;
        if (const auto* blk = std::get_if<frontend::BlockStmt>(&s->node)) {
            for (const auto& st : blk->statements) self(self, st.get());
        } else if (const auto* iff = std::get_if<frontend::IfStmt>(&s->node)) {
            for (const auto& br : iff->branches) self(self, br.body.get());
            self(self, iff->elseBranch.get());
            self(self, iff->afterBranch.get());
        } else if (const auto* fl = std::get_if<frontend::ForInStmt>(&s->node)) {
            self(self, fl->body.get());
        } else if (const auto* wl = std::get_if<frontend::WhileStmt>(&s->node)) {
            self(self, wl->body.get());
        } else if (const auto* ret = std::get_if<frontend::ReturnStmt>(&s->node)) {
            if (!ret->values.empty()) hint = inferExpr(inferExpr, ret->values.front().get());
        }
    };
    scanStmt(scanStmt, m.body.get());
    return hint.empty() ? "string[]" : hint;
}

inline frontend::TypeRef makeSimpleTypeRef(std::string_view typeStr, std::vector<std::string>& storage) {
    frontend::TypeRef tr;
    std::string s(typeStr);
    if (s.ends_with("[]")) {
        tr.isArray = true;
        s.resize(s.size() - 2);
    }
    storage.push_back(std::move(s));
    tr.name = storage.back();
    return tr;
}

inline std::string emitCallForProp(std::string_view propObj,
                                   const std::string& propName,
                                   bool isOutParam,
                                   const std::string& outParamType,
                                   const std::string& retTypeStr) {
    std::string code;
    if (isOutParam) {
        const std::string varName = "__v_" + propName;
        std::string initExpr = "null";
        if (outParamType == "string") initExpr = "\"\"";
        else if (outParamType == "bool") initExpr = "false";
        else if (outParamType == "int") initExpr = "0";
        else if (outParamType.ends_with("[]")) initExpr = "[]";
        code += "        " + varName + ": " + outParamType + " = " + initExpr + ";\n";
        code += "        " + std::string(propObj) + "." + propName + " <- " + varName + ";\n";
        if (isKnownListProp(propName)) {
            code += "        emitList_" + propName + " <- " + varName + ";\n";
        } else {
            code += "        Console.log <- \"__KPROP__:" + propName + "=\" + " + varName + ";\n";
        }
        return code;
    }

    if (isKnownListProp(propName)) {
        if (retTypeStr == "string") {
            code += "        Console.log <- \"__KPROP_ITEM__:" + propName + "=\" + " +
                    std::string(propObj) + "." + propName + ";\n";
        } else if (retTypeStr == "Dependency") {
            code += "        __d_" + propName + ": Dependency = " + std::string(propObj) + "." + propName + ";\n";
            code += "        emitDep <- \"" + propName + "\", __d_" + propName + ";\n";
        } else if (retTypeStr == "Plugin") {
            code += "        __pl_" + propName + ": Plugin = " + std::string(propObj) + "." + propName + ";\n";
            code += "        emitPlugin <- \"" + propName + "\", __pl_" + propName + ";\n";
        } else if (retTypeStr == "Repository") {
            code += "        __rp_" + propName + ": Repository = " + std::string(propObj) + "." + propName + ";\n";
            code += "        emitRepo <- \"" + propName + "\", __rp_" + propName + ";\n";
        } else if (retTypeStr == "NativeLib") {
            code += "        __nl_" + propName + ": NativeLib = " + std::string(propObj) + "." + propName + ";\n";
            code += "        emitNative <- \"" + propName + "\", __nl_" + propName + ";\n";
        } else if (retTypeStr == "Dependency[]") {
            code += "        for __it in " + std::string(propObj) + "." + propName + " => emitDep <- \"" + propName + "\", __it;\n";
        } else if (retTypeStr == "Plugin[]") {
            code += "        for __it in " + std::string(propObj) + "." + propName + " => emitPlugin <- \"" + propName + "\", __it;\n";
        } else if (retTypeStr == "Repository[]") {
            code += "        for __it in " + std::string(propObj) + "." + propName + " => emitRepo <- \"" + propName + "\", __it;\n";
        } else if (retTypeStr == "NativeLib[]") {
            code += "        for __it in " + std::string(propObj) + "." + propName + " => emitNative <- \"" + propName + "\", __it;\n";
        } else {
            // string[] or ArrayList<string>
            code += "        for __it in " + std::string(propObj) + "." + propName +
                    " => Console.log <- \"__KPROP_ITEM__:" + propName + "=\" + __it;\n";
        }
        return code;
    }

    code += "        Console.log <- \"__KPROP__:" + propName + "=\" + " +
            std::string(propObj) + "." + propName + ";\n";
    return code;
}

inline void applyPropOutput(const std::vector<std::string>& lines,
                            const std::unordered_set<std::string>& executedListProps,
                            core::ProjectProps& props) {
    // Clear list props that were dynamically executed so partial static extraction doesn't duplicate items.
    for (const auto& name : executedListProps) {
        if (name == "depends") props.depends.clear();
        else if (name == "shade") props.shade.clear();
        else if (name == "compileOnly") props.compileOnly.clear();
        else if (name == "runtimeOnly") props.runtimeOnly.clear();
        else if (name == "testDepends") props.testDepends.clear();
        else if (name == "plugins") props.plugins.clear();
        else if (name == "repositories") props.repositories.clear();
        else if (name == "resources") props.resources.clear();
        else if (name == "nativeLibs") props.nativeLibs.clear();
        else if (name == "targets") props.targets.clear();
    }
    if (!executedListProps.empty()) {
        std::vector<core::DependencyEntry> kept;
        kept.reserve(props.dependencyEntries.size());
        for (const auto& e : props.dependencyEntries) {
            bool drop = false;
            if (e.scope == core::DependencyScope::Compile && executedListProps.contains("depends")) drop = true;
            else if (e.scope == core::DependencyScope::Shade && executedListProps.contains("shade")) drop = true;
            else if (e.scope == core::DependencyScope::CompileOnly && executedListProps.contains("compileOnly")) drop = true;
            else if (e.scope == core::DependencyScope::RuntimeOnly && executedListProps.contains("runtimeOnly")) drop = true;
            else if (e.scope == core::DependencyScope::Test && executedListProps.contains("testDepends")) drop = true;
            else if (e.scope == core::DependencyScope::Plugin && executedListProps.contains("plugins")) drop = true;
            if (!drop) kept.push_back(e);
        }
        props.dependencyEntries = std::move(kept);
    }

    auto parseBool = [](std::string_view v) -> bool {
        return v == "true" || v == "1";
    };
    auto parseInt = [](const std::string& v, int32_t& out) -> bool {
        try {
            out = static_cast<int32_t>(std::stol(v));
            return true;
        } catch (...) {
            return false;
        }
    };

    for (const auto& line : lines) {
        if (line.starts_with("__KPROP__:")) {
            const std::string_view rest = std::string_view(line).substr(10);
            const size_t eq = rest.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string_view key = rest.substr(0, eq);
            const std::string val(rest.substr(eq + 1));

            if (key == "name") props.name = val;
            else if (key == "version") props.version = val;
            else if (key == "kinetVersion") props.kinetVersion = val;
            else if (key == "entry") props.entry = val;
            else if (key == "output") props.output = val;
            else if (key == "target") props.target = val;
            else if (key == "sysroot") props.sysroot = val;
            else if (key == "checkInfiniteLoops") props.checkInfiniteLoops = parseBool(val);
            else if (key == "strictWarnings" || key == "warningsAsErrors") props.strictWarnings = parseBool(val);
            else if (key == "strictUnknownMarks") props.strictUnknownMarks = parseBool(val);
            else if (key == "noGcLint") props.noGcLint = parseBool(val);
            else if (key == "maxStructuresPerFile") {
                int32_t n = -1;
                if (parseInt(val, n)) props.maxStructuresPerFile = n;
            } else if (key == "optLevel") {
                int32_t n = 2;
                if (parseInt(val, n)) props.optLevel = std::clamp(n, 0, 3);
            } else if (key == "gcThreshold") {
                int32_t n = 64;
                if (parseInt(val, n)) props.gcThreshold = std::max(16, n);
            } else if (key == "kind") {
                const std::string lw = toLowerAscii(val);
                if (lw.find("library") != std::string::npos || lw == "lib") props.kind = core::ProjectKind::Library;
                else if (lw.find("plugin") != std::string::npos) props.kind = core::ProjectKind::Plugin;
                else if (lw.find("app") != std::string::npos) props.kind = core::ProjectKind::App;
            } else if (key == "targetMode") {
                const std::string up = toUpperAscii(val);
                if (up.find("JIT") != std::string::npos) props.targetMode = core::TargetMode::JIT;
                else if (up.find("AOT") != std::string::npos) props.targetMode = core::TargetMode::AOT;
                else if (up.find("VM") != std::string::npos) props.targetMode = core::TargetMode::VM;
            }
        } else if (line.starts_with("__KPROP_ITEM__:")) {
            const std::string_view rest = std::string_view(line).substr(15);
            const size_t eq = rest.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string_view key = rest.substr(0, eq);
            const std::string val(rest.substr(eq + 1));
            if (val.empty()) continue;

            if (key == "resources") props.resources.push_back(val);
            else if (key == "nativeLibs") props.nativeLibs.push_back(val);
            else if (key == "repositories") props.repositories.push_back(val);
            else if (key == "targets") props.targets.push_back(val);
            else if (key == "depends" || key == "shade" || key == "compileOnly" ||
                     key == "runtimeOnly" || key == "testDepends" || key == "plugins") {
                core::DependencyEntry e;
                e.path = val;
                e.scope = defaultScopeForProp(key);
                pushDepEntry(props, e);
            }
        } else if (line.starts_with("__KPROP_DEP__:")) {
            const std::string_view rest = std::string_view(line).substr(14);
            const size_t eq = rest.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string_view key = rest.substr(0, eq);
            const auto f = splitPipeFields(rest.substr(eq + 1));
            if (f.size() < 8) continue;
            core::DependencyEntry e;
            e.path = f[0];
            const std::string& urlVal = f[1];
            const std::string& refVal = f[2];
            const std::string& subVal = f[3];
            e.scope = parseScopeName(f[4], defaultScopeForProp(key));
            e.transitive = parseBool(f[5]);
            e.optional = parseBool(f[6]);
            e.version = f[7];
            if (e.path.empty() && !urlVal.empty()) {
                e.path = urlVal;
                if (!refVal.empty()) e.path += "@" + refVal;
                else if (!e.version.empty()) e.path += "@" + e.version;
                if (!subVal.empty()) e.path += "::" + subVal;
            } else if (!e.path.empty() && !e.version.empty() &&
                       e.path.find('@') == std::string::npos &&
                       !e.path.starts_with(".") && !e.path.starts_with("/")) {
                e.path += "@" + e.version;
            }
            if (!e.path.empty()) pushDepEntry(props, e);
        } else if (line.starts_with("__KPROP_PLUG__:")) {
            const std::string_view rest = std::string_view(line).substr(15);
            const size_t eq = rest.find('=');
            if (eq == std::string_view::npos) continue;
            const auto f = splitPipeFields(rest.substr(eq + 1));
            if (f.size() < 5) continue;
            if (!parseBool(f[4])) continue; // enabled == false
            core::DependencyEntry e;
            e.path = f[0];
            e.scope = core::DependencyScope::Plugin;
            e.version = f[3];
            if (e.path.empty() && !f[1].empty()) {
                e.path = f[1];
                if (!f[2].empty()) e.path += "@" + f[2];
                else if (!e.version.empty()) e.path += "@" + e.version;
            }
            if (!e.path.empty()) pushDepEntry(props, e);
        } else if (line.starts_with("__KPROP_REPO__:")) {
            const std::string_view rest = std::string_view(line).substr(15);
            const size_t eq = rest.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string val(rest.substr(eq + 1));
            if (!val.empty()) props.repositories.push_back(val);
        } else if (line.starts_with("__KPROP_NATIVE__:")) {
            const std::string_view rest = std::string_view(line).substr(17);
            const size_t eq = rest.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string val(rest.substr(eq + 1));
            if (!val.empty()) props.nativeLibs.push_back(val);
        }
    }
}

} // namespace props_detail

/// Executes dynamic Kinet code inside any `props { ... }` declarations found in `targetPrograms`
/// using the real compiler + VM pipeline, updating `props` with computed values.
/// Purely static `props.kn` files return immediately with zero VM overhead.
inline bool executeProps(const std::vector<const frontend::Program*>& corePrograms,
                         const std::vector<const frontend::Program*>& targetPrograms,
                         core::ProjectProps& props,
                         std::string* outError = nullptr,
                         const PropsExecOptions& options = {}) {
    struct TargetPropsClass {
        const frontend::Program* prog = nullptr;
        const frontend::ClassDecl* cls = nullptr;
    };
    std::vector<TargetPropsClass> found;
    bool anyDynamic = false;
    for (const auto* prog : targetPrograms) {
        if (!prog) continue;
        for (const auto& d : prog->declarations) {
            if (!d) continue;
            if (const auto* cls = std::get_if<frontend::ClassDecl>(&d->node); cls && cls->isProps) {
                found.push_back({prog, cls});
                if (props_detail::hasDynamicPropsCode(*cls)) anyDynamic = true;
            }
        }
    }
    if (found.empty() || !anyDynamic) return true;

    std::vector<std::string> strPool;
    strPool.reserve(64);
    std::vector<frontend::Program> syntheticPrograms;
    syntheticPrograms.reserve(found.size());
    std::unordered_set<std::string> executedListProps;

    std::string driverSrc;
    driverSrc += "class __KinetPropsDriver {\n";
    driverSrc += "    emitDep {\n";
    driverSrc += "        -arg key: string;\n";
    driverSrc += "        -arg d: Dependency;\n";
    driverSrc += "        sep: string = \"\\x1f\";\n";
    driverSrc += "        Console.log <- \"__KPROP_DEP__:\" + key + \"=\" + d.path + sep + d.url + sep + d.ref + sep + d.subpath + sep + d.scope.name + sep + d.transitive + sep + d.optional + sep + d.version;\n";
    driverSrc += "    }\n";
    driverSrc += "    emitPlugin {\n";
    driverSrc += "        -arg key: string;\n";
    driverSrc += "        -arg p: Plugin;\n";
    driverSrc += "        sep: string = \"\\x1f\";\n";
    driverSrc += "        Console.log <- \"__KPROP_PLUG__:\" + key + \"=\" + p.path + sep + p.url + sep + p.ref + sep + p.version + sep + p.enabled;\n";
    driverSrc += "    }\n";
    driverSrc += "    emitRepo {\n";
    driverSrc += "        -arg key: string;\n";
    driverSrc += "        -arg r: Repository;\n";
    driverSrc += "        Console.log <- \"__KPROP_REPO__:\" + key + \"=\" + r.url;\n";
    driverSrc += "    }\n";
    driverSrc += "    emitNative {\n";
    driverSrc += "        -arg key: string;\n";
    driverSrc += "        -arg n: NativeLib;\n";
    driverSrc += "        Console.log <- \"__KPROP_NATIVE__:\" + key + \"=\" + n.path;\n";
    driverSrc += "    }\n";

    std::string mainBody;
    std::string extraListEmitters;

    for (size_t ci = 0; ci < found.size(); ++ci) {
        const auto& srcCls = *found[ci].cls;
        const auto* srcProg = found[ci].prog;
        strPool.push_back("__KinetProps_" + std::to_string(ci));
        const std::string& synthName = strPool.back();

        frontend::Program synProg;
        synProg.namespacePath = srcProg->namespacePath;
        synProg.imports = srcProg->imports;

        frontend::ClassDecl cls;
        for (const auto& mk : srcCls.marks) {
            cls.marks.push_back(frontend::AstCloner::cloneMark(mk, {}));
        }
        cls.accessModifier = "public";
        cls.isProps = false;
        cls.name = synthName;
        for (const auto& f : srcCls.fields) {
            frontend::FieldDecl nf;
            for (const auto& mk : f.marks) {
                nf.marks.push_back(frontend::AstCloner::cloneMark(mk, {}));
            }
            nf.accessModifier = f.accessModifier;
            nf.isClassManage = f.isClassManage;
            nf.isLock = f.isLock;
            nf.isEmbody = f.isEmbody;
            nf.isChain = f.isChain;
            nf.memoryColor = f.memoryColor;
            nf.name = f.name;
            if (f.type) nf.type = frontend::AstCloner::cloneTypeRef(*f.type, {});
            nf.initializer = frontend::AstCloner::cloneExpr(f.initializer.get(), {});
            cls.fields.push_back(std::move(nf));
        }

        mainBody += "        __p" + std::to_string(ci) + ": " + synthName + " = new " + synthName + ";\n";

        for (const auto& m : srcCls.methods) {
            if (!m.isProp) {
                cls.methods.push_back(frontend::AstCloner::cloneMethodDecl(m, {}, true));
                continue;
            }
            if (!props_detail::isKnownProp(m.name)) continue;

            frontend::MethodDecl nm = frontend::AstCloner::cloneMethodDecl(m, {}, true);
            nm.isProp = false;
            nm.accessModifier = "public";

            const std::string propName(m.name);
            const bool isOutParam = (nm.returnTypes.empty() && nm.params.size() == 1);
            std::string outParamType;
            std::string retTypeStr;

            if (isOutParam) {
                const auto& pt = nm.params[0].type;
                outParamType = std::string(pt.name) + (pt.isArray ? "[]" : "");
                if (props_detail::isKnownListProp(propName)) {
                    executedListProps.insert(propName);
                    extraListEmitters += "    emitList_" + propName + " {\n";
                    extraListEmitters += "        -arg v: " + outParamType + ";\n";
                    if (outParamType == "Dependency[]") {
                        extraListEmitters += "        for __it in v => emitDep <- \"" + propName + "\", __it;\n";
                    } else if (outParamType == "Plugin[]") {
                        extraListEmitters += "        for __it in v => emitPlugin <- \"" + propName + "\", __it;\n";
                    } else if (outParamType == "Repository[]") {
                        extraListEmitters += "        for __it in v => emitRepo <- \"" + propName + "\", __it;\n";
                    } else if (outParamType == "NativeLib[]") {
                        extraListEmitters += "        for __it in v => emitNative <- \"" + propName + "\", __it;\n";
                    } else if (outParamType == "string") {
                        extraListEmitters += "        Console.log <- \"__KPROP_ITEM__:" + propName + "=\" + v;\n";
                    } else {
                        extraListEmitters += "        for __it in v => Console.log <- \"__KPROP_ITEM__:" + propName + "=\" + __it;\n";
                    }
                    extraListEmitters += "    }\n";
                }
            } else {
                if (nm.returnTypes.empty()) {
                    if (props_detail::isKnownListProp(propName)) {
                        retTypeStr = props_detail::inferListPropTypeFromBody(nm);
                    } else {
                        retTypeStr = std::string(props_detail::inferDefaultPropReturnType(propName));
                    }
                    if (!retTypeStr.empty()) {
                        nm.returnTypes.push_back(props_detail::makeSimpleTypeRef(retTypeStr, strPool));
                    }
                } else {
                    const auto& rt = nm.returnTypes.front();
                    retTypeStr = std::string(rt.name) + (rt.isArray ? "[]" : "");
                }
                if (props_detail::isKnownListProp(propName)) {
                    executedListProps.insert(propName);
                }
            }

            mainBody += props_detail::emitCallForProp("__p" + std::to_string(ci), propName,
                                                      isOutParam, outParamType, retTypeStr);
            cls.methods.push_back(std::move(nm));
        }

        auto decl = std::make_unique<frontend::Decl>();
        decl->span = srcCls.methods.empty() ? core::Span{} : srcCls.methods.front().body->span;
        decl->node = std::move(cls);
        synProg.declarations.push_back(std::move(decl));
        syntheticPrograms.push_back(std::move(synProg));
    }

    driverSrc += extraListEmitters;
    driverSrc += "    main {\n";
    driverSrc += mainBody;
    driverSrc += "    }\n";
    driverSrc += "}\n";

    frontend::Lexer lexer(driverSrc);
    const auto lexRes = lexer.tokenize();
    if (!lexRes.errors.empty()) {
        if (outError) *outError = "props driver lex error: " + lexRes.errors.front().message;
        return false;
    }
    frontend::Parser parser(lexRes.tokens);
    frontend::Program driverProg = parser.parseProgram();
    if (!parser.errors().empty()) {
        if (outError) *outError = "props driver parse error: " + parser.errors().front().message;
        return false;
    }

    std::vector<const frontend::Program*> allProgs;
    allProgs.reserve(corePrograms.size() + syntheticPrograms.size() + 1);
    for (const auto* cp : corePrograms) allProgs.push_back(cp);
    for (const auto& sp : syntheticPrograms) allProgs.push_back(&sp);
    allProgs.push_back(&driverProg);

    sema::TypeChecker tc;
    tc.setTarget(options.target);
    auto semaCtx = tc.analyze(allProgs);
    bool hasErrors = false;
    std::string firstErr;
    for (const auto& d : semaCtx.diagnostics) {
        if (!d.isWarning) {
            hasErrors = true;
            if (firstErr.empty()) firstErr = d.message;
        }
    }
    if (hasErrors) {
        if (outError) *outError = "props.kn semantic error: " + firstErr;
        return false;
    }

    ir::Compiler compiler;
    const auto compRes = compiler.compile(allProgs, semaCtx);
    if (!compRes.ok()) {
        if (outError && !compRes.errors.empty()) {
            *outError = "props.kn compile error: " + compRes.errors.front().message;
        }
        return false;
    }

    VirtualMachine vm;
    VmConfig cfg;
    cfg.stdoutStream = nullptr;
    cfg.initialGcThreshold = options.initialGcThreshold;
    cfg.target = options.target;
    const VmResult res = vm.execute(compRes.module, "__KinetPropsDriver::main", cfg);
    if (!res.ok) {
        if (outError) *outError = "props.kn runtime error: " + res.error;
        return false;
    }

    props_detail::applyPropOutput(res.output, executedListProps, props);
    return true;
}

} // namespace kinet::vm
