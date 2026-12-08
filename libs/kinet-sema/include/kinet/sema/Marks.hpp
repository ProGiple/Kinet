#pragma once

#include "kinet/core/Span.h"
#include "kinet/frontend/Ast.hpp"
#include "kinet/sema/Types.hpp"

#include <cctype>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kinet::sema {

struct SemaContext;
struct ClassSymbol;
struct FieldSig;
struct MethodSig;
struct ParamSig;
struct LocalSymbol;

inline std::string pascalToKebab(std::string_view pascal) {
    std::string out;
    out.reserve(pascal.size() + 4);
    for (size_t i = 0; i < pascal.size(); ++i) {
        const auto c = static_cast<unsigned char>(pascal[i]);
        if (std::isupper(c) != 0) {
            if (i > 0) {
                const auto prev = static_cast<unsigned char>(pascal[i - 1]);
                const bool prevLowerOrDigit = (std::islower(prev) != 0 || std::isdigit(prev) != 0);
                const bool nextLower = (i + 1 < pascal.size() &&
                                        std::islower(static_cast<unsigned char>(pascal[i + 1])) != 0);
                if (prevLowerOrDigit || (std::isupper(prev) != 0 && nextLower)) {
                    out.push_back('-');
                }
            }
            out.push_back(static_cast<char>(std::tolower(c)));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

enum class MarkTarget : uint32_t {
    None          = 0,
    Class         = 1u << 0,
    Frame         = 1u << 1,
    Contract      = 1u << 2,
    Mark          = 1u << 3,
    MarkProcessor = 1u << 4,
    Field         = 1u << 5,
    Method        = 1u << 6,
    Param         = 1u << 7,
    GenericParam  = 1u << 8,
    Var           = 1u << 9,
    Loop          = 1u << 10,
    Stmt          = 1u << 11,
    Enum          = 1u << 12,
    Project       = 1u << 13,
    TypeDecl      = Class | Frame | Contract | Enum,
    Any           = 0xFFFFFFFFu
};

constexpr MarkTarget operator|(MarkTarget a, MarkTarget b) noexcept {
    return static_cast<MarkTarget>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

constexpr bool hasTarget(MarkTarget mask, MarkTarget target) noexcept {
    return (static_cast<uint32_t>(mask) & static_cast<uint32_t>(target)) != 0;
}

inline std::string_view markTargetName(MarkTarget target) noexcept {
    switch (target) {
        case MarkTarget::Class:         return "class";
        case MarkTarget::Frame:         return "frame";
        case MarkTarget::Contract:      return "contract";
        case MarkTarget::Mark:          return "mark";
        case MarkTarget::MarkProcessor: return "mark-processor";
        case MarkTarget::Field:         return "field";
        case MarkTarget::Method:        return "method";
        case MarkTarget::Param:         return "parameter";
        case MarkTarget::GenericParam:  return "generic parameter";
        case MarkTarget::Var:           return "variable";
        case MarkTarget::Loop:          return "loop";
        case MarkTarget::Stmt:          return "statement";
        case MarkTarget::Enum:          return "enum";
        case MarkTarget::Project:       return "project";
        default:                        return "construct";
    }
}

inline MarkTarget parseApplicationTarget(std::string_view name) noexcept {
    if (name == "CLASS")          return MarkTarget::Class;
    if (name == "FRAME")          return MarkTarget::Frame;
    if (name == "CONTRACT")       return MarkTarget::Contract;
    if (name == "MARK")           return MarkTarget::Mark;
    if (name == "MARK_PROCESSOR") return MarkTarget::MarkProcessor;
    if (name == "FIELD")          return MarkTarget::Field;
    if (name == "METHOD")         return MarkTarget::Method;
    if (name == "PARAM")          return MarkTarget::Param;
    if (name == "GENERIC_PARAM")  return MarkTarget::GenericParam;
    if (name == "VAR")            return MarkTarget::Var;
    if (name == "LOOP")           return MarkTarget::Loop;
    if (name == "STMT")           return MarkTarget::Stmt;
    if (name == "TYPE_DECL")      return MarkTarget::TypeDecl;
    if (name == "ANY")            return MarkTarget::Any;
    if (name == "ENUM")           return MarkTarget::Enum;
    return MarkTarget::None;
}

struct MarkFieldParam {
    std::string name{};
    TypeID type = kErrorType;
    bool hasDefault = false;
};

struct MarkProcessorContext {
    const frontend::Mark& mark;
    MarkTarget target = MarkTarget::None;
    SemaContext* sema = nullptr;

    ClassSymbol* classSym = nullptr;
    FieldSig* fieldSym = nullptr;
    MethodSig* methodSym = nullptr;
    ParamSig* paramSym = nullptr;
    LocalSymbol* localSym = nullptr;
    const frontend::Stmt* stmt = nullptr;

    std::vector<const frontend::Mark*> allMarks{};
    size_t markIndex = 0;
    size_t markCount = 1;

    std::function<void(std::string, core::Span)> reportError{};
    std::function<void(std::string, core::Span)> reportWarning{};
};

struct MarkDefinition {
    std::string className{};
    std::string namespaceName{};
    std::string kebabName{};
    MarkTarget allowedTargets = MarkTarget::Any;
    bool allowMultiple = false;
    bool isRuntime = false;
    int32_t order = 0;
    std::vector<MarkFieldParam> fields{};
    std::vector<frontend::Mark> metaMarks{};
    std::function<void(MarkProcessorContext&)> onCompile{};
    std::function<void(MarkProcessorContext&)> onCompileBatch{};
};

struct FinishProcessorContext {
    SemaContext* sema = nullptr;
    std::function<void(std::string, core::Span)> reportError{};
    std::function<void(std::string, core::Span)> reportWarning{};
};

class MarkRegistry {
public:
    bool registerDefinition(MarkDefinition def) {
        if (auto it = byKebab_.find(def.kebabName); it != byKebab_.end()) {
            if (it->second.namespaceName == def.namespaceName) {
                return false;
            }
            if (auto pit = processors_.find(def.kebabName); pit != processors_.end() && !def.onCompile) {
                def.onCompile = pit->second;
            }
            if (auto bit = batchProcessors_.find(def.kebabName); bit != batchProcessors_.end() && !def.onCompileBatch) {
                def.onCompileBatch = bit->second;
            }
            it->second = std::move(def);
            return true;
        }
        if (auto pit = processors_.find(def.kebabName); pit != processors_.end() && !def.onCompile) {
            def.onCompile = pit->second;
        }
        if (auto bit = batchProcessors_.find(def.kebabName); bit != batchProcessors_.end() && !def.onCompileBatch) {
            def.onCompileBatch = bit->second;
        }
        std::string key = def.kebabName;
        byKebab_.emplace(std::move(key), std::move(def));
        return true;
    }

    void setProcessor(std::string_view kebabOrPascalName,
                      std::function<void(MarkProcessorContext&)> callback) {
        const std::string key = pascalToKebab(kebabOrPascalName);
        processors_[key] = callback;
        if (MarkDefinition* def = findMutable(key)) {
            def->onCompile = std::move(callback);
        }
    }

    void setBatchProcessor(std::string_view kebabOrPascalName,
                           std::function<void(MarkProcessorContext&)> callback) {
        const std::string key = pascalToKebab(kebabOrPascalName);
        batchProcessors_[key] = callback;
        if (MarkDefinition* def = findMutable(key)) {
            def->onCompileBatch = std::move(callback);
        }
    }

    const MarkDefinition* find(std::string_view kebabName) const noexcept {
        if (auto it = byKebab_.find(kebabName); it != byKebab_.end()) {
            return &it->second;
        }
        return nullptr;
    }

    MarkDefinition* findMutable(std::string_view kebabName) noexcept {
        if (auto it = byKebab_.find(kebabName); it != byKebab_.end()) {
            return &it->second;
        }
        return nullptr;
    }

    void addFinishProcessor(std::function<void(FinishProcessorContext&)> callback) {
        finishProcessors_.push_back(std::move(callback));
    }

    const std::vector<std::function<void(FinishProcessorContext&)>>& finishProcessors() const noexcept {
        return finishProcessors_;
    }

    void setStrictUnknownMarks(bool strict) noexcept {
        strictUnknownMarks_ = strict;
    }

    bool isStrictUnknownMarks() const noexcept {
        return strictUnknownMarks_;
    }

private:
    std::unordered_map<std::string, MarkDefinition, TransparentStringHash, std::equal_to<>> byKebab_;
    std::unordered_map<std::string, std::function<void(MarkProcessorContext&)>, TransparentStringHash, std::equal_to<>> processors_;
    std::unordered_map<std::string, std::function<void(MarkProcessorContext&)>, TransparentStringHash, std::equal_to<>> batchProcessors_;
    std::vector<std::function<void(FinishProcessorContext&)>> finishProcessors_;
    bool strictUnknownMarks_ = false;
};

}
