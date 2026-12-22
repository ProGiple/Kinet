#pragma once

#include "kinet/ir/Compiler.hpp"
#include "kinet/sema/TypeChecker.hpp"
#include "kinet/vm/Vm.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kinet::vm {

namespace detail {

inline constexpr size_t kInvalidIdx = std::numeric_limits<size_t>::max();
inline constexpr uint64_t kTagMask     = 0xFFFF000000000000ULL;
inline constexpr uint64_t kIdxMask     = 0x0000FFFFFFFFFFFFULL;
inline constexpr uint64_t kTagTarget   = 1ULL << 48;
inline constexpr uint64_t kTagTemplate = 2ULL << 48;

inline uint64_t encodeTargetHandle(size_t idx) noexcept {
    return kTagTarget | static_cast<uint64_t>(idx);
}

inline uint64_t encodeTemplateHandle(size_t idx) noexcept {
    return kTagTemplate | static_cast<uint64_t>(idx);
}

struct CapturedVal {
    std::string name{};
    sema::TypeID typeId = sema::kErrorType;
    bool isString = false;
    bool isFloat = false;
    bool isHandle = false;
    uint64_t rawVal = 0;
    std::string strVal{};
};

struct TemplateInstance {
    const frontend::LambdaExpr* lambda = nullptr;
    std::vector<CapturedVal> captures{};
};

enum class HandleKind : uint8_t {
    Target,
    ArgBuilder,
    Argument,
    MethodBuilder,
    FieldBuilder,
    CtorBuilder,
    DtorBuilder,
    ClassBuilder,
    PendingMethod,
    PendingField,
    PendingClass
};

struct PendingMarkArg {
    std::string name{};
    sema::TypeID type = sema::kIntType;
    int64_t intVal = 0;
    double floatVal = 0.0;
    std::string strVal{};
};

struct PendingMarkSpec {
    sema::TypeID markType = sema::kErrorType;
    std::string kebabName{};
    std::vector<PendingMarkArg> args{};
};

struct ArgData {
    sema::TypeID type = sema::kIntType;
    std::string explicitName{};
    std::string resolvedName{};
    std::optional<uint64_t> defaultTplHandle{};
    bool isLock = false;
    bool isLink = false;
    bool isCopy = false;
    bool isProvided = false;
    sema::ParamMode mode = sema::ParamMode::Safe;
    bool hasExplicitMode = false;
    std::vector<sema::TypeID> markTypes{};
    std::vector<PendingMarkSpec> markSpecs{};
};

struct MethodBuilderData {
    sema::ClassSymbol* ownerCls = nullptr;
    std::string name{};
    std::string accessModifier = "public";
    std::optional<sema::TypeID> returnType{};
    std::string unifier = "0";
    bool isNoGc = false;
    bool isLock = false;
    bool isClassManage = false;
    bool isLazy = false;
    bool isAsync = false;
    bool isEmbody = false;
    bool isAutoProviding = false;
    std::optional<sema::TypeID> overrideFor{};
    std::vector<std::string> requiredPhases{};
    std::vector<uint64_t> argHandles{};
    std::vector<uint64_t> requireTpls{};
    std::vector<uint64_t> ensureTpls{};
    std::vector<std::pair<frontend::DeferKind, uint64_t>> defers{};
    std::vector<sema::TypeID> markTypes{};
    std::vector<PendingMarkSpec> markSpecs{};
    std::optional<uint64_t> bodyTplHandle{};
};

struct FieldBuilderData {
    sema::ClassSymbol* ownerCls = nullptr;
    std::string name{};
    sema::TypeID type = sema::kIntType;
    std::string accessModifier = "public";
    std::optional<sema::MemoryColor> memoryColor{};
    bool isLock = false;
    bool isEmbody = false;
    bool isClassManage = false;
    bool isChain = false;
    std::string chainBase{};
    std::string chainField{};
    std::optional<uint64_t> initTplHandle{};
    std::vector<sema::TypeID> markTypes{};
    std::vector<PendingMarkSpec> markSpecs{};
};

struct CtorBuilderData {
    sema::ClassSymbol* ownerCls = nullptr;
    std::string accessModifier = "public";
    std::string unifier = "0";
    bool isNoGc = false;
    bool isClassManage = false;
    std::vector<uint64_t> argHandles{};
    std::vector<uint64_t> requireTpls{};
    struct BaseConstruct {
        sema::TypeID baseType = sema::kErrorType;
        std::vector<uint64_t> argTplHandles{};
    };
    std::vector<BaseConstruct> baseConstructs{};
    std::optional<uint64_t> bodyTplHandle{};
};

struct DtorBuilderData {
    sema::ClassSymbol* ownerCls = nullptr;
    bool isNoGc = false;
    std::optional<uint64_t> bodyTplHandle{};
};

struct ClassBuilderData {
    std::string name{};
    std::string ns{};
    std::string accessModifier = "public";
    std::optional<sema::MemoryColor> memoryColor{};
    bool isFrame = false;
    bool isContract = false;
    bool isLambdaContract = false;
    bool isTemplate = false;
    bool isEnum = false;
    bool isSealed = false;
    bool isLock = false;
    bool isNoGc = false;
    bool isPacked = false;
    std::vector<sema::TypeID> parents{};
    std::vector<sema::TypeID> contracts{};
    std::vector<sema::TypeID> markTypes{};
    std::vector<PendingMarkSpec> markSpecs{};
    std::vector<std::string> enumEntries{};
    std::vector<uint64_t> fieldHandles{};
    std::vector<uint64_t> methodHandles{};
};

struct PendingMethodData {
    sema::ClassSymbol* ownerCls = nullptr;
    sema::MethodSig sig{};
    std::unique_ptr<frontend::MethodDecl> decl{};
    std::vector<uint64_t> argHandles{};
    std::vector<uint64_t> requireTpls{};
    std::vector<uint64_t> ensureTpls{};
    std::vector<std::pair<frontend::DeferKind, uint64_t>> defers{};
    std::vector<CtorBuilderData::BaseConstruct> baseConstructs{};
    std::optional<uint64_t> bodyTplHandle{};
    std::vector<PendingMarkSpec> markSpecs{};
    bool isRegistered = false;
};

struct PendingFieldData {
    sema::ClassSymbol* ownerCls = nullptr;
    sema::FieldSig sig{};
    std::unique_ptr<frontend::FieldDecl> decl{};
    std::optional<uint64_t> initTplHandle{};
    std::vector<PendingMarkSpec> markSpecs{};
    bool isRegistered = false;
};

struct PendingClassData {
    ClassBuilderData spec{};
    bool isRegistered = false;
};

struct TargetHandle {
    HandleKind handleKind = HandleKind::Target;
    sema::MarkTarget kind = sema::MarkTarget::None;
    sema::ClassSymbol* classSym = nullptr;
    std::string_view fieldName{};
    sema::FieldSig* fieldSym = nullptr;
    size_t methodIdx = kInvalidIdx;
    size_t paramIdx = kInvalidIdx;
    sema::LocalSymbol* localSym = nullptr;
    const frontend::Stmt* stmt = nullptr;

    std::shared_ptr<ArgData> argData{};
    std::shared_ptr<MethodBuilderData> methodBuilder{};
    std::shared_ptr<FieldBuilderData> fieldBuilder{};
    std::shared_ptr<CtorBuilderData> ctorBuilder{};
    std::shared_ptr<DtorBuilderData> dtorBuilder{};
    std::shared_ptr<ClassBuilderData> classBuilder{};
    std::shared_ptr<PendingMethodData> pendingMethod{};
    std::shared_ptr<PendingFieldData> pendingField{};
    std::shared_ptr<PendingClassData> pendingClass{};

    sema::FieldSig* resolveField() const noexcept {
        if (fieldSym) return fieldSym;
        if (classSym && !fieldName.empty()) {
            if (auto it = classSym->fields.find(fieldName); it != classSym->fields.end()) {
                return &it->second;
            }
        }
        return nullptr;
    }

    sema::MethodSig* resolveMethod() const noexcept {
        if (classSym && methodIdx != kInvalidIdx && methodIdx < classSym->methods.size()) {
            return &classSym->methods[methodIdx];
        }
        return nullptr;
    }

    sema::ParamSig* resolveParam() const noexcept {
        if (sema::MethodSig* m = resolveMethod()) {
            if (paramIdx != kInvalidIdx && paramIdx < m->params.size()) {
                return &m->params[paramIdx];
            }
        }
        return nullptr;
    }
};

struct ProcessorState {
    std::vector<TargetHandle> handles{};
    std::vector<TemplateInstance> templates{};

    ProcessorState() {
        handles.emplace_back();
        templates.emplace_back();
    }

    uint64_t allocHandle(TargetHandle th) {
        const size_t idx = handles.size();
        handles.push_back(std::move(th));
        return encodeTargetHandle(idx);
    }

    TargetHandle* getHandle(uint64_t raw) noexcept {
        if ((raw & kTagMask) != kTagTarget) return nullptr;
        const size_t idx = static_cast<size_t>(raw & kIdxMask);
        if (idx == 0 || idx >= handles.size()) return nullptr;
        return &handles[idx];
    }
};

inline bool isClassLikeTarget(sema::MarkTarget t) noexcept {
    return t == sema::MarkTarget::Class ||
           t == sema::MarkTarget::Frame ||
           t == sema::MarkTarget::Contract ||
           t == sema::MarkTarget::Enum;
}

inline bool isStmtLikeTarget(sema::MarkTarget t) noexcept {
    return t == sema::MarkTarget::Stmt || t == sema::MarkTarget::Loop;
}

inline std::string capitalizeName(std::string_view sv) {
    std::string out(sv);
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

inline bool matchesExpectedTargetClass(std::string_view expectedTargetCls, sema::MarkTarget actual) noexcept {
    if (expectedTargetCls.empty() || expectedTargetCls == "CompileTarget" || expectedTargetCls == "ReflectTarget") return true;
    if (expectedTargetCls == "CompileProject") return actual == sema::MarkTarget::Project;
    if (expectedTargetCls == "CompileClass" || expectedTargetCls == "TypeMeta") return isClassLikeTarget(actual);
    if (expectedTargetCls == "CompileField" || expectedTargetCls == "FieldMeta") return actual == sema::MarkTarget::Field;
    if (expectedTargetCls == "CompileMethod" || expectedTargetCls == "MethodMeta") return actual == sema::MarkTarget::Method;
    if (expectedTargetCls == "CompileParam" || expectedTargetCls == "ParamMeta") return actual == sema::MarkTarget::Param;
    if (expectedTargetCls == "CompileVar") return actual == sema::MarkTarget::Var;
    if (expectedTargetCls == "CompileStmt") return isStmtLikeTarget(actual);
    if (expectedTargetCls == "LockableCompileTarget") {
        return isClassLikeTarget(actual) || actual == sema::MarkTarget::Field ||
               actual == sema::MarkTarget::Method || actual == sema::MarkTarget::Param ||
               actual == sema::MarkTarget::Var;
    }
    if (expectedTargetCls == "ClassManageableCompileTarget") {
        return actual == sema::MarkTarget::Field || actual == sema::MarkTarget::Method;
    }
    if (expectedTargetCls == "NoGcCompileTarget") {
        return isClassLikeTarget(actual) || actual == sema::MarkTarget::Method;
    }
    if (expectedTargetCls == "CheckRequireCompileTarget") {
        return isClassLikeTarget(actual) || actual == sema::MarkTarget::Var;
    }
    if (expectedTargetCls == "AsyncThreadCompileTarget") {
        return actual == sema::MarkTarget::Method || actual == sema::MarkTarget::Param;
    }
    return true;
}

inline size_t findMethodIndex(sema::ClassSymbol* cls, const sema::MethodSig* m) noexcept {
    if (!cls || !m) return kInvalidIdx;
    for (size_t i = 0; i < cls->methods.size(); ++i) {
        if (&cls->methods[i] == m) return i;
    }
    return kInvalidIdx;
}

inline size_t findParamIndex(sema::MethodSig* m, const sema::ParamSig* p) noexcept {
    if (!m || !p) return kInvalidIdx;
    for (size_t i = 0; i < m->params.size(); ++i) {
        if (&m->params[i] == p) return i;
    }
    return kInvalidIdx;
}

inline std::string accessToString(uint8_t ord) {
    switch (ord) {
        case 1: return "private";
        case 2: return "protected";
        case 3: return "internal";
        case 4: return "package";
        default: return "public";
    }
}

inline uint8_t stringToAccessOrd(std::string_view s) noexcept {
    if (s == "private") return 1;
    if (s == "protected") return 2;
    if (s == "internal") return 3;
    if (s == "package") return 4;
    return 0;
}

inline sema::MemoryColor ordToMemoryColor(uint8_t ord) noexcept {
    switch (ord) {
        case 0: return sema::MemoryColor::Value;
        case 1: return sema::MemoryColor::Safe;
        case 2: return sema::MemoryColor::Scoped;
        case 3: return sema::MemoryColor::Manual;
        case 4: return sema::MemoryColor::Arena;
        case 5: return sema::MemoryColor::BorrowLink;
        default: return sema::MemoryColor::Safe;
    }
}

inline uint8_t memoryColorToOrd(sema::MemoryColor c) noexcept {
    switch (c) {
        case sema::MemoryColor::Value: return 0;
        case sema::MemoryColor::Safe: return 1;
        case sema::MemoryColor::Scoped: return 2;
        case sema::MemoryColor::Manual: return 3;
        case sema::MemoryColor::Arena: return 4;
        case sema::MemoryColor::BorrowLink: return 5;
    }
    return 1;
}

inline uint8_t paramModeToOrd(sema::ParamMode m) noexcept {
    switch (m) {
        case sema::ParamMode::Value: return 0;
        case sema::ParamMode::Safe: return 1;
        case sema::ParamMode::MoveScoped: return 2;
        case sema::ParamMode::Manual: return 3;
        case sema::ParamMode::BorrowLink: return 5;
        case sema::ParamMode::Copy: return 1;
    }
    return 1;
}

inline sema::ParamMode ordToParamMode(uint8_t ord) noexcept {
    switch (ord) {
        case 0: return sema::ParamMode::Value;
        case 1: return sema::ParamMode::Safe;
        case 2: return sema::ParamMode::MoveScoped;
        case 3: return sema::ParamMode::Manual;
        case 5: return sema::ParamMode::BorrowLink;
        default: return sema::ParamMode::Safe;
    }
}

inline std::optional<TemplateInstance> resolveTemplate(ProcessorState& st,
                                                       const ir::BytecodeModule& mod,
                                                       uint64_t raw) {
    if ((raw & kTagMask) == kTagTemplate) {
        const size_t idx = static_cast<size_t>(raw & kIdxMask);
        if (idx > 0 && idx < st.templates.size()) return st.templates[idx];
        return std::nullopt;
    }
    if ((raw & kTagMask) == 0 && raw < mod.codeTemplates.size()) {
        return TemplateInstance{.lambda = mod.codeTemplates[static_cast<size_t>(raw)].lambda, .captures = {}};
    }
    return std::nullopt;
}

inline frontend::TypeRef cloneTypeRef(const frontend::TypeRef& src, sema::SemaContext*  ) {
    return src;
}

inline frontend::ExprPtr cloneExpr(const frontend::Expr* src,
                                   const TemplateInstance* tpl,
                                   sema::SemaContext* semaCtx,
                                   ProcessorState& st);

inline frontend::StmtPtr cloneStmt(const frontend::Stmt* src,
                                   const TemplateInstance* tpl,
                                   sema::SemaContext* semaCtx,
                                   ProcessorState& st);

inline frontend::ExprPtr makeFoldedSelect(const CapturedVal& cap,
                                          sema::SemaContext* semaCtx,
                                          ProcessorState& st,
                                          core::Span span) {
    TargetHandle* th = st.getHandle(cap.rawVal);
    if (!th) return nullptr;
    if (th->handleKind == HandleKind::Argument && th->argData) {
        const std::string& nm = !th->argData->resolvedName.empty()
            ? th->argData->resolvedName
            : (!th->argData->explicitName.empty() ? th->argData->explicitName : std::string("arg0"));
        return frontend::makeExpr(span, frontend::IdentExpr{.name = semaCtx->internString(nm)});
    }
    if (th->handleKind == HandleKind::Target) {
        if (sema::ParamSig* ps = th->resolveParam()) {
            return frontend::makeExpr(span, frontend::IdentExpr{.name = ps->name});
        }
        if (sema::FieldSig* fs = th->resolveField()) {
            if (fs->isClassManage) {
                return frontend::makeExpr(span, frontend::IdentExpr{.name = fs->name});
            }
            return frontend::makeExpr(span, frontend::MemberExpr{
                .object = frontend::makeExpr(span, frontend::IdentExpr{.name = "this"}),
                .member = fs->name,
                .isNullSafe = false
            });
        }
    }
    if (th->handleKind == HandleKind::PendingField && th->pendingField) {
        const auto& fs = th->pendingField->sig;
        if (fs.isClassManage) {
            return frontend::makeExpr(span, frontend::IdentExpr{.name = fs.name});
        }
        return frontend::makeExpr(span, frontend::MemberExpr{
            .object = frontend::makeExpr(span, frontend::IdentExpr{.name = "this"}),
            .member = fs.name,
            .isNullSafe = false
        });
    }
    return nullptr;
}

inline frontend::ExprPtr tryFoldTemplateExpr(const frontend::Expr* src,
                                              const TemplateInstance* tpl,
                                              sema::SemaContext* semaCtx,
                                              ProcessorState& st) {
    if (!src || !tpl) return nullptr;
    if (const auto* grp = std::get_if<frontend::GroupingExpr>(&src->node)) {
        if (auto inner = tryFoldTemplateExpr(grp->inner.get(), tpl, semaCtx, st)) {
            return inner;
        }
        return nullptr;
    }
    const frontend::MemberExpr* mem = std::get_if<frontend::MemberExpr>(&src->node);
    const frontend::CallExpr* call = std::get_if<frontend::CallExpr>(&src->node);
    if (call) {
        mem = std::get_if<frontend::MemberExpr>(&call->callee->node);
    }
    if (mem && mem->member == "select") {
        if (const auto* id = std::get_if<frontend::IdentExpr>(&mem->object->node)) {
            for (const auto& cap : tpl->captures) {
                if (cap.name == id->name && cap.isHandle) {
                    if (auto folded = makeFoldedSelect(cap, semaCtx, st, src->span)) return folded;
                }
            }
        }
    }
    if (call && mem && mem->member == "set" && !call->args.empty()) {
        if (const auto* id = std::get_if<frontend::IdentExpr>(&mem->object->node)) {
            for (const auto& cap : tpl->captures) {
                if (cap.name == id->name && cap.isHandle) {
                    if (auto lhs = makeFoldedSelect(cap, semaCtx, st, src->span)) {
                        const frontend::Expr* valExpr = (call->args.size() >= 2)
                            ? call->args[1].value.get()
                            : call->args[0].value.get();
                        return frontend::makeExpr(src->span, frontend::BinaryExpr{
                            .left = std::move(lhs),
                            .op = frontend::TokenKind::Assign,
                            .right = cloneExpr(valExpr, tpl, semaCtx, st)
                        });
                    }
                }
            }
        }
    }
    if (mem && (mem->member == "name" || mem->member == "fqn" || mem->member == "typeName")) {
        if (const auto* id = std::get_if<frontend::IdentExpr>(&mem->object->node)) {
            for (const auto& cap : tpl->captures) {
                if (cap.name == id->name && cap.isHandle) {
                    std::string val;
                    if ((cap.rawVal & kTagMask) == 0 && cap.rawVal != 0 && semaCtx) {
                        const sema::TypeID tid = static_cast<sema::TypeID>(cap.rawVal);
                        if (mem->member == "name") val = semaCtx->types.get(tid).name;
                        else if (mem->member == "fqn") {
                            if (auto* cs = semaCtx->findClassByType(tid)) val = cs->fqn;
                            else val = semaCtx->types.get(tid).name;
                        }
                    } else if (TargetHandle* th = st.getHandle(cap.rawVal)) {
                        if (mem->member == "name") {
                            if (th->handleKind == HandleKind::Argument && th->argData) {
                                val = !th->argData->resolvedName.empty() ? th->argData->resolvedName : th->argData->explicitName;
                            } else if (auto* fs = th->resolveField()) val = std::string(fs->name);
                            else if (auto* ms = th->resolveMethod()) val = std::string(ms->name);
                            else if (auto* ps = th->resolveParam()) val = std::string(ps->name);
                            else if (th->classSym && th->classSym->decl) val = std::string(th->classSym->decl->name);
                        } else if (mem->member == "fqn" && th->classSym) {
                            val = th->classSym->fqn;
                        } else if (mem->member == "typeName" && semaCtx) {
                            if (auto* fs = th->resolveField()) val = semaCtx->types.get(fs->type).name;
                            else if (auto* ps = th->resolveParam()) val = semaCtx->types.get(ps->type).name;
                        }
                    }
                    std::string quoted = "\"" + val + "\"";
                    return frontend::makeExpr(src->span, frontend::LiteralExpr{
                        .kind = frontend::TokenKind::StringLiteral,
                        .value = semaCtx->internString(std::move(quoted))
                    });
                }
            }
        }
    }
    return nullptr;
}

inline frontend::ExprPtr cloneExpr(const frontend::Expr* src,
                                   const TemplateInstance* tpl,
                                   sema::SemaContext* semaCtx,
                                   ProcessorState& st) {
    if (!src) return nullptr;
    if (auto folded = tryFoldTemplateExpr(src, tpl, semaCtx, st)) {
        return folded;
    }
    return std::visit([&](const auto& node) -> frontend::ExprPtr {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, frontend::LiteralExpr>) {
            return frontend::makeExpr(src->span, node);
        } else if constexpr (std::is_same_v<T, frontend::IdentExpr>) {
            if (tpl) {
                for (const auto& cap : tpl->captures) {
                    if (cap.name == node.name && !cap.isHandle) {
                        if (cap.isString) {
                            std::string quoted = "\"" + cap.strVal + "\"";
                            return frontend::makeExpr(src->span, frontend::LiteralExpr{
                                .kind = frontend::TokenKind::StringLiteral,
                                .value = semaCtx->internString(std::move(quoted))
                            });
                        } else if (cap.typeId == sema::kBoolType) {
                            return frontend::makeExpr(src->span, frontend::LiteralExpr{
                                .kind = (cap.rawVal != 0) ? frontend::TokenKind::KwTrue : frontend::TokenKind::KwFalse,
                                .value = (cap.rawVal != 0) ? "true" : "false"
                            });
                        } else if (cap.isFloat) {
                            double d = 0.0;
                            std::memcpy(&d, &cap.rawVal, sizeof(d));
                            return frontend::makeExpr(src->span, frontend::LiteralExpr{
                                .kind = frontend::TokenKind::FloatLiteral,
                                .value = semaCtx->internString(std::to_string(d))
                            });
                        } else if (semaCtx && semaCtx->types.isInteger(cap.typeId)) {
                            const int64_t iv = static_cast<int64_t>(cap.rawVal);
                            if (iv < 0) {
                                return frontend::makeExpr(src->span, frontend::UnaryExpr{
                                    .op = frontend::TokenKind::Minus,
                                    .operand = frontend::makeExpr(src->span, frontend::LiteralExpr{
                                        .kind = frontend::TokenKind::IntLiteral,
                                        .value = semaCtx->internString(std::to_string(-iv))
                                    }),
                                    .isPostfix = false
                                });
                            }
                            return frontend::makeExpr(src->span, frontend::LiteralExpr{
                                .kind = frontend::TokenKind::IntLiteral,
                                .value = semaCtx->internString(std::to_string(iv))
                            });
                        }
                    }
                }
            }
            return frontend::makeExpr(src->span, node);
        } else if constexpr (std::is_same_v<T, frontend::GroupingExpr>) {
            return frontend::makeExpr(src->span, frontend::GroupingExpr{
                .inner = cloneExpr(node.inner.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::UnaryExpr>) {
            return frontend::makeExpr(src->span, frontend::UnaryExpr{
                .op = node.op,
                .operand = cloneExpr(node.operand.get(), tpl, semaCtx, st),
                .isPostfix = node.isPostfix
            });
        } else if constexpr (std::is_same_v<T, frontend::BinaryExpr>) {
            return frontend::makeExpr(src->span, frontend::BinaryExpr{
                .left = cloneExpr(node.left.get(), tpl, semaCtx, st),
                .op = node.op,
                .right = cloneExpr(node.right.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::TernaryExpr>) {
            return frontend::makeExpr(src->span, frontend::TernaryExpr{
                .condition = cloneExpr(node.condition.get(), tpl, semaCtx, st),
                .thenExpr = cloneExpr(node.thenExpr.get(), tpl, semaCtx, st),
                .elseExpr = cloneExpr(node.elseExpr.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::MemberExpr>) {
            return frontend::makeExpr(src->span, frontend::MemberExpr{
                .object = cloneExpr(node.object.get(), tpl, semaCtx, st),
                .member = node.member,
                .isNullSafe = node.isNullSafe
            });
        } else if constexpr (std::is_same_v<T, frontend::IndexExpr>) {
            return frontend::makeExpr(src->span, frontend::IndexExpr{
                .object = cloneExpr(node.object.get(), tpl, semaCtx, st),
                .index = cloneExpr(node.index.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::CallExpr>) {
            std::vector<frontend::CallArg> cArgs;
            cArgs.reserve(node.args.size());
            for (const auto& a : node.args) {
                cArgs.push_back(frontend::CallArg{
                    .name = a.name,
                    .value = cloneExpr(a.value.get(), tpl, semaCtx, st)
                });
            }
            return frontend::makeExpr(src->span, frontend::CallExpr{
                .callee = cloneExpr(node.callee.get(), tpl, semaCtx, st),
                .args = std::move(cArgs)
            });
        } else if constexpr (std::is_same_v<T, frontend::NewExpr>) {
            return frontend::makeExpr(src->span, frontend::NewExpr{
                .type = cloneTypeRef(node.type, semaCtx),
                .unifier = node.unifier,
                .isInferredType = node.isInferredType
            });
        } else if constexpr (std::is_same_v<T, frontend::UnifierExpr>) {
            return frontend::makeExpr(src->span, frontend::UnifierExpr{
                .target = cloneExpr(node.target.get(), tpl, semaCtx, st),
                .unifier = node.unifier
            });
        } else if constexpr (std::is_same_v<T, frontend::CastExpr>) {
            return frontend::makeExpr(src->span, frontend::CastExpr{
                .expr = cloneExpr(node.expr.get(), tpl, semaCtx, st),
                .targetType = cloneTypeRef(node.targetType, semaCtx),
                .binding = node.binding
            });
        } else if constexpr (std::is_same_v<T, frontend::ArrayLiteralExpr>) {
            std::vector<frontend::ExprPtr> elems;
            for (const auto& el : node.elements) elems.push_back(cloneExpr(el.get(), tpl, semaCtx, st));
            return frontend::makeExpr(src->span, frontend::ArrayLiteralExpr{.elements = std::move(elems)});
        } else if constexpr (std::is_same_v<T, frontend::TupleExpr>) {
            std::vector<frontend::ExprPtr> elems;
            for (const auto& el : node.elements) elems.push_back(cloneExpr(el.get(), tpl, semaCtx, st));
            return frontend::makeExpr(src->span, frontend::TupleExpr{.elements = std::move(elems)});
        } else if constexpr (std::is_same_v<T, frontend::BuiltinOpExpr>) {
            std::optional<frontend::TypeRef> tr;
            if (node.targetType) tr = cloneTypeRef(*node.targetType, semaCtx);
            return frontend::makeExpr(src->span, frontend::BuiltinOpExpr{
                .opName = node.opName,
                .target = node.target,
                .targetType = std::move(tr)
            });
        } else if constexpr (std::is_same_v<T, frontend::FunExpr>) {
            return frontend::makeExpr(src->span, frontend::FunExpr{
                .target = cloneExpr(node.target.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::RangeExpr>) {
            return frontend::makeExpr(src->span, frontend::RangeExpr{
                .start = cloneExpr(node.start.get(), tpl, semaCtx, st),
                .end = cloneExpr(node.end.get(), tpl, semaCtx, st),
                .isExclusive = node.isExclusive
            });
        } else if constexpr (std::is_same_v<T, frontend::CopyExpr>) {
            return frontend::makeExpr(src->span, frontend::CopyExpr{
                .operand = cloneExpr(node.operand.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::ExceptionalWrapExpr>) {
            return frontend::makeExpr(src->span, frontend::ExceptionalWrapExpr{
                .inner = cloneExpr(node.inner.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::CascadeExpr>) {
            std::vector<frontend::CallArg> clonedArgs;
            clonedArgs.reserve(node.args.size());
            for (const auto& a : node.args) {
                clonedArgs.push_back(frontend::CallArg{
                    .name = a.name,
                    .value = cloneExpr(a.value.get(), tpl, semaCtx, st),
                    .span = a.span
                });
            }
            return frontend::makeExpr(src->span, frontend::CascadeExpr{
                .target = cloneExpr(node.target.get(), tpl, semaCtx, st),
                .member = node.member,
                .assignOp = node.assignOp,
                .assignRhs = cloneExpr(node.assignRhs.get(), tpl, semaCtx, st),
                .hasFlowArgs = node.hasFlowArgs,
                .args = std::move(clonedArgs)
            });
        } else {
            return frontend::makeExpr(src->span, frontend::LiteralExpr{
                .kind = frontend::TokenKind::KwNull, .value = "null"
            });
        }
    }, src->node);
}

inline frontend::StmtPtr cloneStmt(const frontend::Stmt* src,
                                   const TemplateInstance* tpl,
                                   sema::SemaContext* semaCtx,
                                   ProcessorState& st) {
    if (!src) return nullptr;
    frontend::StmtPtr out = std::visit([&](const auto& node) -> frontend::StmtPtr {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, frontend::BlockStmt>) {
            frontend::BlockStmt blk;
            for (const auto& s : node.statements) blk.statements.push_back(cloneStmt(s.get(), tpl, semaCtx, st));
            return frontend::makeStmt(src->span, std::move(blk));
        } else if constexpr (std::is_same_v<T, frontend::VarDeclStmt>) {
            frontend::VarDeclStmt vd;
            vd.isLock = node.isLock;
            vd.isClassManage = node.isClassManage;
            vd.isLazy = node.isLazy;
            vd.memoryColor = node.memoryColor;
            vd.name = node.name;
            if (node.type) vd.type = cloneTypeRef(*node.type, semaCtx);
            vd.initializer = cloneExpr(node.initializer.get(), tpl, semaCtx, st);
            return frontend::makeStmt(src->span, std::move(vd));
        } else if constexpr (std::is_same_v<T, frontend::ExprStmt>) {
            return frontend::makeStmt(src->span, frontend::ExprStmt{
                .expr = cloneExpr(node.expr.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::IfStmt>) {
            frontend::IfStmt ifs;
            for (const auto& br : node.branches) {
                ifs.branches.push_back(frontend::IfBranch{
                    .span = br.span,
                    .condition = cloneExpr(br.condition.get(), tpl, semaCtx, st),
                    .body = cloneStmt(br.body.get(), tpl, semaCtx, st)
                });
            }
            ifs.elseBranch = cloneStmt(node.elseBranch.get(), tpl, semaCtx, st);
            ifs.afterBranch = cloneStmt(node.afterBranch.get(), tpl, semaCtx, st);
            return frontend::makeStmt(src->span, std::move(ifs));
        } else if constexpr (std::is_same_v<T, frontend::WhileStmt>) {
            return frontend::makeStmt(src->span, frontend::WhileStmt{
                .condition = cloneExpr(node.condition.get(), tpl, semaCtx, st),
                .body = cloneStmt(node.body.get(), tpl, semaCtx, st),
                .afterBranch = cloneStmt(node.afterBranch.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::DoWhileStmt>) {
            return frontend::makeStmt(src->span, frontend::DoWhileStmt{
                .body = cloneStmt(node.body.get(), tpl, semaCtx, st),
                .condition = cloneExpr(node.condition.get(), tpl, semaCtx, st),
                .afterBranch = cloneStmt(node.afterBranch.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::ForInStmt>) {
            return frontend::makeStmt(src->span, frontend::ForInStmt{
                .varName = node.varName,
                .startOrIterable = cloneExpr(node.startOrIterable.get(), tpl, semaCtx, st),
                .rangeEnd = cloneExpr(node.rangeEnd.get(), tpl, semaCtx, st),
                .step = cloneExpr(node.step.get(), tpl, semaCtx, st),
                .isExclusive = node.isExclusive,
                .isReverse = node.isReverse,
                .body = cloneStmt(node.body.get(), tpl, semaCtx, st),
                .elseBranch = cloneStmt(node.elseBranch.get(), tpl, semaCtx, st),
                .afterBranch = cloneStmt(node.afterBranch.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::ReturnStmt>) {
            frontend::ReturnStmt rs;
            for (const auto& v : node.values) rs.values.push_back(cloneExpr(v.get(), tpl, semaCtx, st));
            return frontend::makeStmt(src->span, std::move(rs));
        } else if constexpr (std::is_same_v<T, frontend::LoopControlStmt>) {
            return frontend::makeStmt(src->span, node);
        } else if constexpr (std::is_same_v<T, frontend::EnsureStmt>) {
            return frontend::makeStmt(src->span, frontend::EnsureStmt{
                .condition = cloneExpr(node.condition.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::DeferStmt>) {
            return frontend::makeStmt(src->span, frontend::DeferStmt{
                .kind = node.kind,
                .body = cloneStmt(node.body.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::DeleteStmt>) {
            return frontend::makeStmt(src->span, frontend::DeleteStmt{
                .target = cloneExpr(node.target.get(), tpl, semaCtx, st)
            });
        } else if constexpr (std::is_same_v<T, frontend::ArenaStmt>) {
            return frontend::makeStmt(src->span, frontend::ArenaStmt{
                .sizeExpr = cloneExpr(node.sizeExpr.get(), tpl, semaCtx, st),
                .body = cloneStmt(node.body.get(), tpl, semaCtx, st)
            });
        } else {
            return frontend::makeStmt(src->span, frontend::BlockStmt{});
        }
    }, src->node);
    for (const auto& mk : src->marks) {
        frontend::Mark cm;
        cm.span = mk.span;
        cm.name = mk.name;
        for (const auto& a : mk.args) {
            cm.args.push_back(frontend::CallArg{
                .name = a.name,
                .value = cloneExpr(a.value.get(), tpl, semaCtx, st)
            });
        }
        out->marks.push_back(std::move(cm));
    }
    return out;
}

inline const frontend::Stmt* instantiateTemplateBlock(ProcessorState& st,
                                                    const ir::BytecodeModule& mod,
                                                    sema::SemaContext* semaCtx,
                                                    uint64_t tplHandle,
                                                    core::Span span,
                                                    bool wrapExprAsReturn = false) {
    auto tpl = resolveTemplate(st, mod, tplHandle);
    if (!tpl || !tpl->lambda || tpl->lambda->methods.empty()) return nullptr;
    const auto& lm = tpl->lambda->methods[0];
    frontend::StmtPtr cloned;
    if (lm.body) {
        cloned = cloneStmt(lm.body.get(), &(*tpl), semaCtx, st);
    } else if (lm.exprBody) {
        frontend::BlockStmt blk;
        if (wrapExprAsReturn) {
            frontend::ReturnStmt rs;
            rs.values.push_back(cloneExpr(lm.exprBody.get(), &(*tpl), semaCtx, st));
            blk.statements.push_back(frontend::makeStmt(span, std::move(rs)));
        } else {
            blk.statements.push_back(frontend::makeStmt(span, frontend::ExprStmt{
                .expr = cloneExpr(lm.exprBody.get(), &(*tpl), semaCtx, st)
            }));
        }
        cloned = frontend::makeStmt(span, std::move(blk));
    }
    if (!cloned) return nullptr;
    const frontend::Stmt* ptr = cloned.get();
    semaCtx->ownedStmts.push_back(std::move(cloned));
    return ptr;
}

inline const frontend::Expr* instantiateTemplateExpr(ProcessorState& st,
                                                   const ir::BytecodeModule& mod,
                                                   sema::SemaContext* semaCtx,
                                                   uint64_t tplHandle) {
    auto tpl = resolveTemplate(st, mod, tplHandle);
    if (!tpl || !tpl->lambda || tpl->lambda->methods.empty() || !tpl->lambda->methods[0].exprBody) {
        return nullptr;
    }
    frontend::ExprPtr cloned = cloneExpr(tpl->lambda->methods[0].exprBody.get(), &(*tpl), semaCtx, st);
    if (!cloned) return nullptr;
    const frontend::Expr* ptr = cloned.get();
    semaCtx->ownedExprs.push_back(std::move(cloned));
    return ptr;
}

inline std::string_view assignArgName(sema::SemaContext* semaCtx,
                                      const sema::ClassSymbol* cls,
                                      const std::vector<sema::ParamSig>& existingParams,
                                      ArgData& arg) {
    if (!arg.resolvedName.empty()) return semaCtx->internString(arg.resolvedName);
    if (!arg.explicitName.empty()) {
        arg.resolvedName = arg.explicitName;
        return semaCtx->internString(arg.resolvedName);
    }
    auto collides = [&](std::string_view candidate) -> bool {
        for (const auto& p : existingParams) {
            if (p.name == candidate) return true;
        }
        if (cls && cls->fields.contains(candidate)) return true;
        return false;
    };
    int idx = 0;
    while (true) {
        std::string cand = "arg" + std::to_string(idx++);
        if (!collides(cand)) {
            arg.resolvedName = std::move(cand);
            return semaCtx->internString(arg.resolvedName);
        }
    }
}

inline sema::ParamSig makeParamSigFromArg(sema::SemaContext* semaCtx,
                                          const ir::BytecodeModule& mod,
                                          ProcessorState& st,
                                          const sema::ClassSymbol* cls,
                                          const std::vector<sema::ParamSig>& existingParams,
                                          ArgData& arg) {
    const std::string_view pName = assignArgName(semaCtx, cls, existingParams, arg);
    sema::ParamMode mode = arg.mode;
    if (!arg.hasExplicitMode) {
        if (arg.isLink) mode = sema::ParamMode::BorrowLink;
        else if (arg.isCopy) mode = sema::ParamMode::Copy;
        else if (semaCtx->types.isValueType(arg.type)) mode = sema::ParamMode::Value;
        else mode = sema::ParamMode::Safe;
    }
    sema::ParamSig p;
    p.name = pName;
    p.type = arg.type;
    p.mode = mode;
    p.isLock = arg.isLock;
    p.isProvided = arg.isProvided;
    p.hasDefault = arg.defaultTplHandle.has_value();
    if (arg.defaultTplHandle.has_value()) {
        p.defaultValueExpr = instantiateTemplateExpr(st, mod, semaCtx, *arg.defaultTplHandle);
    }
    for (const sema::TypeID mt : arg.markTypes) {
        if (const sema::ClassSymbol* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
            p.appliedMarks.push_back(sema::pascalToKebab(mCls->decl->name));
        }
    }
    return p;
}

inline uint8_t readEnumOrd(uint64_t objHandle, VmHeap& heap) noexcept {
    if (objHandle == 0) return 0;
    ObjectHeader* obj = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(objHandle));
    if (!obj) return 0;
    const uint64_t* slots = heap.objectSlots(obj);
    return static_cast<uint8_t>(slots[0]);
}

inline int64_t parseMarkInt(std::string_view raw) noexcept {
    int64_t val = 0;
    bool neg = false;
    size_t i = 0;
    if (!raw.empty() && raw[0] == '-') { neg = true; i = 1; }
    for (; i < raw.size(); ++i) {
        if (raw[i] == '_') continue;
        if (raw[i] < '0' || raw[i] > '9') break;
        val = val * 10 + (raw[i] - '0');
    }
    return neg ? -val : val;
}

inline std::string unescapeMarkStr(std::string_view raw) {
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        raw = raw.substr(1, raw.size() - 2);
    }
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            switch (raw[++i]) {
                case 'n': out.push_back('\n'); break;
                case 't': out.push_back('\t'); break;
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                default: out.push_back(raw[i]); break;
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

inline void writeMarkExprToSlots(const frontend::Expr& expr,
                                 sema::TypeID fieldType,
                                 uint64_t* dstSlots,
                                 VmHeap& heap) {
    if (const auto* un = std::get_if<frontend::UnaryExpr>(&expr.node);
        un && !un->isPostfix && un->op == frontend::TokenKind::Minus) {
        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&un->operand->node);
            lit && lit->kind == frontend::TokenKind::IntLiteral) {
            const int64_t v = -parseMarkInt(lit->value);
            std::memcpy(dstSlots, &v, sizeof(v));
            return;
        }
    }
    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node)) {
        switch (lit->kind) {
            case frontend::TokenKind::IntLiteral: {
                const int64_t v = parseMarkInt(lit->value);
                if (fieldType == sema::kDoubleType || fieldType == sema::kFloatType) {
                    const double d = static_cast<double>(v);
                    std::memcpy(dstSlots, &d, sizeof(d));
                } else {
                    std::memcpy(dstSlots, &v, sizeof(v));
                }
                return;
            }
            case frontend::TokenKind::FloatLiteral: {
                const double d = std::strtod(std::string(lit->value).c_str(), nullptr);
                std::memcpy(dstSlots, &d, sizeof(d));
                return;
            }
            case frontend::TokenKind::KwTrue:  dstSlots[0] = 1u; return;
            case frontend::TokenKind::KwFalse: dstSlots[0] = 0u; return;
            case frontend::TokenKind::StringLiteral: {
                const std::string s = unescapeMarkStr(lit->value);
                StringFrame::storeToSlots(dstSlots, StringFrame::makeFromView(s));
                return;
            }
            default: return;
        }
    }
    if (const auto* arrLit = std::get_if<frontend::ArrayLiteralExpr>(&expr.node)) {
        const bool isStrArr = (fieldType == sema::kStringType);
        const uint64_t elemSlots = isStrArr ? ir::kStringSlots : 1u;
        ArrayHeader* arr = heap.allocArray(arrLit->elements.size(), elemSlots, isStrArr, HeapColor::Safe, false);
        if (arr) {
            uint64_t* data = heap.arrayData(arr);
            for (size_t i = 0; i < arrLit->elements.size(); ++i) {
                writeMarkExprToSlots(*arrLit->elements[i], isStrArr ? sema::kStringType : sema::kIntType,
                                     data + i * elemSlots, heap);
            }
            dstSlots[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&arr->header));
        }
    }
}

inline ObjectHeader* materializeMarkObject(const frontend::Mark& mark,
                                           std::string_view markClassName,
                                           const sema::SemaContext& sema,
                                           const ir::BytecodeModule& mod,
                                           VmHeap& heap) {
    uint16_t clsIdx = 0xFFFFu;
    for (size_t i = 0; i < mod.classes.size(); ++i) {
        if (mod.classes[i].name == markClassName) { clsIdx = static_cast<uint16_t>(i); break; }
    }
    if (clsIdx == 0xFFFFu) return nullptr;

    const sema::ClassSymbol* clsSym = sema.findClassByType(mod.classes[clsIdx].typeId);
    if (!clsSym || !clsSym->decl) return nullptr;

    ObjectHeader* obj = heap.allocObject(clsIdx, mod.classes[clsIdx].totalSlots, HeapColor::Safe);
    if (!obj) return nullptr;
    uint64_t* slots = heap.objectSlots(obj);

    const auto& fDecls = clsSym->decl->fields;
    std::vector<const frontend::Expr*> bound(fDecls.size(), nullptr);
    for (size_t i = 0; i < mark.args.size(); ++i) {
        size_t fIdx = i;
        if (mark.args[i].name) {
            for (size_t f = 0; f < fDecls.size(); ++f) {
                if (fDecls[f].name == *mark.args[i].name) { fIdx = f; break; }
            }
        }
        if (fIdx < bound.size()) bound[fIdx] = mark.args[i].value.get();
    }

    uint16_t slotOff = 0;
    for (size_t f = 0; f < fDecls.size(); ++f) {
        auto fit = clsSym->fields.find(fDecls[f].name);
        const sema::TypeID ft = (fit != clsSym->fields.end()) ? fit->second.type : sema::kIntType;
        const uint16_t w = (ft == sema::kStringType) ? ir::kStringSlots : 1;
        const frontend::Expr* expr = bound[f] ? bound[f] : fDecls[f].initializer.get();
        if (expr) {
            writeMarkExprToSlots(*expr, ft, slots + slotOff, heap);
        } else if (ft == sema::kStringType) {
            StringFrame::storeToSlots(slots + slotOff, StringFrame::makeFromView(""));
        }
        slotOff = static_cast<uint16_t>(slotOff + w);
    }
    return obj;
}

inline PendingMarkSpec extractPendingMarkFromObj(uint64_t objRaw,
                                                 const sema::SemaContext* semaCtx,
                                                 const ir::BytecodeModule& mod,
                                                 VmHeap& heap) {
    PendingMarkSpec spec;
    if (!semaCtx || objRaw == 0) return spec;
    auto* obj = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(objRaw));
    if (!obj || obj->classIdx >= mod.classes.size()) return spec;
    const auto& rtCls = mod.classes[obj->classIdx];
    spec.markType = rtCls.typeId;
    const sema::ClassSymbol* clsSym = semaCtx->findClassByType(rtCls.typeId);
    if (!clsSym || !clsSym->decl) return spec;
    spec.kebabName = sema::pascalToKebab(clsSym->decl->name);

    const uint64_t* slots = heap.objectSlots(obj);
    uint16_t slotOff = 0;
    for (const auto& fd : clsSym->decl->fields) {
        auto fit = clsSym->fields.find(fd.name);
        const sema::TypeID ft = (fit != clsSym->fields.end()) ? fit->second.type : sema::kIntType;
        const uint16_t w = (ft == sema::kStringType) ? ir::kStringSlots : 1;
        PendingMarkArg arg;
        arg.name = std::string(fd.name);
        arg.type = ft;
        if (ft == sema::kStringType) {
            arg.strVal = std::string(StringFrame::loadFromSlots(slots + slotOff).view());
        } else if (ft == sema::kFloatType || ft == sema::kDoubleType) {
            double d = 0.0;
            std::memcpy(&d, slots + slotOff, sizeof(double));
            arg.floatVal = d;
        } else {
            arg.intVal = static_cast<int64_t>(slots[slotOff]);
        }
        spec.args.push_back(std::move(arg));
        slotOff = static_cast<uint16_t>(slotOff + w);
    }
    return spec;
}

inline frontend::Mark* synthesizeFrontendMark(sema::SemaContext& semaCtx,
                                              const PendingMarkSpec& spec,
                                              core::Span span) {
    auto ownedMark = std::make_unique<frontend::Mark>();
    ownedMark->span = span;
    ownedMark->name = semaCtx.internString(spec.kebabName);

    for (const auto& a : spec.args) {
        frontend::LiteralExpr lit;
        if (a.type == sema::kStringType) {
            lit.kind = frontend::TokenKind::StringLiteral;
            lit.value = semaCtx.internString("\"" + a.strVal + "\"");
        } else if (a.type == sema::kBoolType) {
            lit.kind = (a.intVal != 0) ? frontend::TokenKind::KwTrue : frontend::TokenKind::KwFalse;
            lit.value = (a.intVal != 0) ? "true" : "false";
        } else if (a.type == sema::kFloatType || a.type == sema::kDoubleType) {
            lit.kind = frontend::TokenKind::FloatLiteral;
            lit.value = semaCtx.internString(std::to_string(a.floatVal));
        } else {
            lit.kind = frontend::TokenKind::IntLiteral;
            lit.value = semaCtx.internString(std::to_string(a.intVal));
        }
        auto exprPtr = frontend::makeExpr(span, std::move(lit));
        frontend::CallArg callArg;
        callArg.name = semaCtx.internString(a.name);
        callArg.value = std::move(exprPtr);
        ownedMark->args.push_back(std::move(callArg));
    }

    frontend::Mark* ptr = ownedMark.get();
    semaCtx.ownedMarks.push_back(std::move(ownedMark));
    return ptr;
}

inline void applyDynamicPendingMark(sema::SemaContext* semaCtx,
                                    const PendingMarkSpec& spec,
                                    core::Span span,
                                    sema::MarkTarget target,
                                    sema::ClassSymbol* cls,
                                    sema::FieldSig* field,
                                    sema::MethodSig* method,
                                    sema::ParamSig* param) {
    if (!semaCtx || spec.kebabName.empty()) return;
    frontend::Mark* synMark = synthesizeFrontendMark(*semaCtx, spec, span);
    if (semaCtx->applyDynamicMark) {
        semaCtx->applyDynamicMark(*synMark, target, cls, field, method, param);
    }
}

inline bool handleCompileTargetHostCall(sema::SemaContext* semaCtx,
                                        const ir::BytecodeModule& procMod,
                                        ProcessorState& st,
                                        const std::vector<uint64_t>& vmGlobals,
                                        size_t markCount,
                                        size_t markIndex,
                                        core::Span diagSpan,
                                        const std::function<void(std::string, core::Span)>& reportError,
                                        const std::function<void(std::string, core::Span)>& reportWarning,
                                        uint16_t hostId,
                                        uint64_t* baseRegs,
                                        VmHeap& heap,
                                        std::string& outErr) {
    using ir::HostFuncId;

    const uint64_t selfRaw = baseRegs[0];
    const uint64_t* argRegs = baseRegs + 1;

    if (static_cast<HostFuncId>(hostId) == HostFuncId::CreateCodeTemplate) {
        const size_t tid = static_cast<size_t>(selfRaw);
        if (tid >= procMod.codeTemplates.size()) {
            outErr = "Invalid code template ID";
            return false;
        }
        const auto& desc = procMod.codeTemplates[tid];
        TemplateInstance ti;
        ti.lambda = desc.lambda;
        const uint64_t* cursor = baseRegs + 1;
        for (const auto& cap : desc.captures) {
            CapturedVal cv;
            cv.name = cap.name;
            cv.typeId = cap.typeId;
            cv.isString = cap.isString;
            cv.isFloat = cap.isFloat;
            cv.isHandle = cap.isHandle;
            if (cap.isString) {
                cv.strVal = std::string(StringFrame::loadFromSlots(cursor).view());
                cursor += ir::kStringSlots;
            } else {
                cv.rawVal = *cursor++;
            }
            ti.captures.push_back(std::move(cv));
        }
        const size_t newIdx = st.templates.size();
        st.templates.push_back(std::move(ti));
        baseRegs[0] = encodeTemplateHandle(newIdx);
        return true;
    }

    auto storeStr = [&](std::string_view sv) {
        StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
    };
    auto storeBool = [&](bool b) { baseRegs[0] = b ? 1u : 0u; };
    auto storeInt = [&](int64_t v) { baseRegs[0] = static_cast<uint64_t>(v); };
    auto storeU64Arr = [&](const std::vector<uint64_t>& vals, bool isRef = false) -> bool {
        ArrayHeader* arr = heap.allocArray(vals.size(), 1, false, HeapColor::Safe, isRef);
        if (!arr) {
            outErr = "OutOfMemoryError allocating array";
            return false;
        }
        uint64_t* data = heap.arrayData(arr);
        for (size_t i = 0; i < vals.size(); ++i) data[i] = vals[i];
        baseRegs[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&arr->header));
        return true;
    };
    auto enumVal = [&](uint16_t base, uint8_t ord) -> uint64_t {
        if (base == 0xFFFFu) return 0u;
        const size_t idx = static_cast<size_t>(base) + ord;
        return (idx < vmGlobals.size()) ? vmGlobals[idx] : 0u;
    };
    auto typeNameOf = [&](sema::TypeID tid) -> std::string_view {
        return semaCtx ? std::string_view(semaCtx->types.get(tid).name) : std::string_view{};
    };
    auto hasMarkIn = [](const std::vector<std::string>& applied, std::string_view raw) noexcept {
        const std::string key = sema::pascalToKebab(raw);
        return std::find(applied.begin(), applied.end(), key) != applied.end();
    };
    auto resolveMarkNameFromClass = [&](uint64_t clsHandle) -> std::string {
        if (!semaCtx || (clsHandle & kTagMask) != 0 || clsHandle == 0) return {};
        const sema::ClassSymbol* mCls = semaCtx->findClassByType(static_cast<sema::TypeID>(clsHandle));
        if (mCls && mCls->decl) return sema::pascalToKebab(mCls->decl->name);
        return sema::pascalToKebab(semaCtx->types.get(static_cast<sema::TypeID>(clsHandle)).name);
    };

    switch (static_cast<HostFuncId>(hostId)) {
        case HostFuncId::TypesTuple: {
            if (!semaCtx) { baseRegs[0] = 0; return true; }
            ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
            std::vector<sema::TypeID> elems;
            if (arr) {
                const uint64_t* data = heap.arrayData(arr);
                for (size_t i = 0; i < arr->length; ++i) elems.push_back(static_cast<sema::TypeID>(data[i]));
            }
            baseRegs[0] = semaCtx->types.getOrCreateTuple(std::move(elems));
            return true;
        }
        case HostFuncId::TypesBit:
        case HostFuncId::TypesSbit: {
            if (!semaCtx) { baseRegs[0] = 0; return true; }
            const bool isSgn = (static_cast<HostFuncId>(hostId) == HostFuncId::TypesSbit);
            baseRegs[0] = semaCtx->types.getOrCreateBitInt(static_cast<uint8_t>(argRegs[0]), isSgn);
            return true;
        }
        case HostFuncId::ArgBuilderCreate: {
            TargetHandle th;
            th.handleKind = HandleKind::ArgBuilder;
            th.argData = std::make_shared<ArgData>();
            baseRegs[0] = st.allocHandle(std::move(th));
            return true;
        }
        case HostFuncId::ArgBuilderOfClass: {
            TargetHandle th;
            th.handleKind = HandleKind::ArgBuilder;
            th.argData = std::make_shared<ArgData>();
            th.argData->type = static_cast<sema::TypeID>(argRegs[0]);
            baseRegs[0] = st.allocHandle(std::move(th));
            return true;
        }
        case HostFuncId::ArgBuilderOfClassName: {
            TargetHandle th;
            th.handleKind = HandleKind::ArgBuilder;
            th.argData = std::make_shared<ArgData>();
            th.argData->type = static_cast<sema::TypeID>(argRegs[0]);
            th.argData->explicitName = std::string(StringFrame::loadFromSlots(argRegs + 1).view());
            baseRegs[0] = st.allocHandle(std::move(th));
            return true;
        }
        default: break;
    }

    if ((selfRaw & kTagMask) == 0 && selfRaw != 0) {
        const sema::TypeID tid = static_cast<sema::TypeID>(selfRaw);
        const sema::ClassSymbol* clsSym = semaCtx ? semaCtx->findClassByType(tid) : nullptr;
        const sema::TypeInfo& tInfo = semaCtx->types.get(tid);

        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::TargetGetName:     storeStr(tInfo.name); return true;
            case HostFuncId::TargetMarkCount:   storeInt(clsSym ? static_cast<int64_t>(clsSym->appliedMarks.size()) : 0); return true;
            case HostFuncId::TargetHasMark:     storeBool(clsSym && hasMarkIn(clsSym->appliedMarks, StringFrame::loadFromSlots(argRegs).view())); return true;
            case HostFuncId::TargetHasMarkClass:storeBool(clsSym && hasMarkIn(clsSym->appliedMarks, resolveMarkNameFromClass(argRegs[0]))); return true;
            case HostFuncId::ClassFqn:          storeStr(clsSym ? std::string_view(clsSym->fqn) : std::string_view(tInfo.name)); return true;
            case HostFuncId::ClassNamespace:    storeStr(clsSym ? std::string_view(clsSym->namespaceName) : std::string_view{}); return true;
            case HostFuncId::TypeAccess:        baseRegs[0] = enumVal(procMod.accessEnumGlobalBase, clsSym ? stringToAccessOrd(clsSym->accessModifier) : 0u); return true;
            case HostFuncId::ClassIsContract:   storeBool(clsSym && clsSym->isContract); return true;
            case HostFuncId::ClassIsEnum:       storeBool(clsSym && clsSym->isEnum); return true;
            case HostFuncId::ClassIsFrame:      storeBool(clsSym && clsSym->isFrame); return true;
            case HostFuncId::ClassIsSealed:     storeBool(clsSym && clsSym->isSealed); return true;
            case HostFuncId::ClassIsAbstract:   storeBool(clsSym && clsSym->isAbstract); return true;
            case HostFuncId::ClassIsPacked:     storeBool(clsSym && clsSym->isPacked); return true;
            case HostFuncId::ClassIsLock:       storeBool(clsSym && clsSym->isLock); return true;
            case HostFuncId::ClassIsNoGc:       storeBool(clsSym && clsSym->isNoGc); return true;
            case HostFuncId::TypeIsPrimitive:   storeBool(tInfo.kind == sema::TypeKind::Primitive); return true;
            case HostFuncId::ClassFieldCount:   storeInt(clsSym ? static_cast<int64_t>(clsSym->fields.size()) : 0); return true;
            case HostFuncId::ClassMethodCount:  storeInt(clsSym ? static_cast<int64_t>(clsSym->methods.size()) : 0); return true;
            case HostFuncId::ClassHasField:     storeBool(clsSym && clsSym->hasField(StringFrame::loadFromSlots(argRegs).view())); return true;
            case HostFuncId::ClassHasMethod:    storeBool(clsSym && clsSym->hasMethod(StringFrame::loadFromSlots(argRegs).view())); return true;
            case HostFuncId::ClassAsClass:      baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassNullable:     baseRegs[0] = semaCtx->types.getOrCreateNullable(tid); return true;
            case HostFuncId::ClassArray:        baseRegs[0] = semaCtx->types.getOrCreateArray(tid); return true;
            case HostFuncId::ClassExceptional:  baseRegs[0] = semaCtx->types.getOrCreateExceptional(tid); return true;
            case HostFuncId::ClassExact:        baseRegs[0] = semaCtx->types.getOrCreateExact(tid); return true;
            case HostFuncId::ClassOr:           baseRegs[0] = semaCtx->types.getOrCreateUnion({tid, static_cast<sema::TypeID>(argRegs[0])}); return true;
            case HostFuncId::ClassAtPhase: {
                if (!clsSym) { baseRegs[0] = selfRaw; return true; }
                ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
                uint32_t mask = 0;
                std::string disp;
                if (arr) {
                    const uint64_t* data = heap.arrayData(arr);
                    for (size_t i = 0; i < arr->length; ++i) {
                        const std::string_view ph = StringFrame::loadFromSlots(data + i * ir::kStringSlots).view();
                        const int pi = clsSym->findPhaseIndex(ph);
                        if (pi >= 0) mask |= (1u << static_cast<uint32_t>(pi));
                        if (!disp.empty()) disp += " || ";
                        disp += ph;
                    }
                }
                baseRegs[0] = semaCtx->types.getOrCreatePhased(tid, mask, std::move(disp));
                return true;
            }
            case HostFuncId::ClassIsNullable:    storeBool(tInfo.kind == sema::TypeKind::Nullable); return true;
            case HostFuncId::ClassIsArray:       storeBool(tInfo.kind == sema::TypeKind::Array); return true;
            case HostFuncId::ClassIsExceptional: storeBool(tInfo.kind == sema::TypeKind::Exceptional); return true;
            case HostFuncId::ClassIsExact:       storeBool(tInfo.kind == sema::TypeKind::Exact); return true;
            case HostFuncId::ClassIsUnion:       storeBool(tInfo.kind == sema::TypeKind::Union); return true;
            case HostFuncId::ClassIsTuple:       storeBool(tInfo.kind == sema::TypeKind::Tuple); return true;
            case HostFuncId::ClassIsPhased:      storeBool(tInfo.kind == sema::TypeKind::Phased); return true;
            case HostFuncId::ClassInnerType:     baseRegs[0] = tInfo.inner; return true;
            case HostFuncId::ClassElementTypes: {
                std::vector<uint64_t> elems;
                for (sema::TypeID e : tInfo.elements) elems.push_back(e);
                return storeU64Arr(elems);
            }
            case HostFuncId::ClassEquals:       storeBool(selfRaw == argRegs[0]); return true;
            case HostFuncId::TypeParents: {
                std::vector<uint64_t> ids;
                if (clsSym) {
                    for (sema::TypeID b : clsSym->bases) {
                        auto* bs = semaCtx->findClassByType(b);
                        if (!bs || !bs->isContract) ids.push_back(b);
                    }
                }
                return storeU64Arr(ids);
            }
            case HostFuncId::TypeContracts: {
                std::vector<uint64_t> ids;
                if (clsSym) {
                    for (sema::TypeID b : clsSym->bases) {
                        auto* bs = semaCtx->findClassByType(b);
                        if (bs && bs->isContract) ids.push_back(b);
                    }
                }
                return storeU64Arr(ids);
            }
            case HostFuncId::ClassGetFields: {
                std::vector<uint64_t> ids;
                if (clsSym) {
                    for (std::string_view fn : clsSym->fieldOrder) {
                        if (clsSym->fields.contains(fn)) {
                            ids.push_back(st.allocHandle(TargetHandle{
                                .kind = sema::MarkTarget::Field,
                                .classSym = const_cast<sema::ClassSymbol*>(clsSym),
                                .fieldName = fn
                            }));
                        }
                    }
                }
                return storeU64Arr(ids);
            }
            case HostFuncId::ClassGetMethods: {
                std::vector<uint64_t> ids;
                if (clsSym) {
                    for (size_t i = 0; i < clsSym->methods.size(); ++i) {
                        ids.push_back(st.allocHandle(TargetHandle{
                            .kind = sema::MarkTarget::Method,
                            .classSym = const_cast<sema::ClassSymbol*>(clsSym),
                            .methodIdx = i
                        }));
                    }
                }
                return storeU64Arr(ids);
            }
            default:
                baseRegs[0] = 0u;
                return true;
        }
    }

    TargetHandle* thPtr = st.getHandle(selfRaw);
    if (!thPtr) {
        outErr = "Invalid CompileTarget handle ID";
        return false;
    }

    if (thPtr->handleKind == HandleKind::ArgBuilder && thPtr->argData) {
        auto& ad = *thPtr->argData;
        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::ArgBuilderSetType:         ad.type = static_cast<sema::TypeID>(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ArgBuilderSetName:         ad.explicitName = std::string(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ArgBuilderSetDefaultValue: ad.defaultTplHandle = argRegs[0]; baseRegs[0] = selfRaw; return true;
            case HostFuncId::ArgBuilderSetLock:         ad.isLock = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ArgBuilderSetLink:         ad.isLink = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ArgBuilderSetCopy:         ad.isCopy = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ArgBuilderSetProvided:     ad.isProvided = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ArgBuilderSetMemoryColor:
                ad.mode = ordToParamMode(readEnumOrd(argRegs[0], heap));
                ad.hasExplicitMode = true;
                baseRegs[0] = selfRaw;
                return true;
            case HostFuncId::ArgBuilderAddMark: {
                const sema::TypeID mt = static_cast<sema::TypeID>(argRegs[0]);
                ad.markTypes.push_back(mt);
                if (semaCtx) {
                    if (auto* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
                        PendingMarkSpec spec;
                        spec.markType = mt;
                        spec.kebabName = sema::pascalToKebab(mCls->decl->name);
                        ad.markSpecs.push_back(std::move(spec));
                    }
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::ArgBuilderAddMarkObj: {
                PendingMarkSpec spec = extractPendingMarkFromObj(argRegs[0], semaCtx, procMod, heap);
                if (!spec.kebabName.empty()) {
                    ad.markTypes.push_back(spec.markType);
                    ad.markSpecs.push_back(std::move(spec));
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::ArgBuilderBuild: {
                TargetHandle argH;
                argH.handleKind = HandleKind::Argument;
                argH.argData = std::make_shared<ArgData>(ad);
                baseRegs[0] = st.allocHandle(std::move(argH));
                return true;
            }
            default: break;
        }
    }

    if (thPtr->handleKind == HandleKind::Argument && thPtr->argData) {
        const auto& ad = *thPtr->argData;
        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::ArgGetName:     storeStr(!ad.resolvedName.empty() ? std::string_view(ad.resolvedName) : std::string_view(ad.explicitName)); return true;
            case HostFuncId::ArgGetType:     baseRegs[0] = ad.type; return true;
            case HostFuncId::ArgIsLock:      storeBool(ad.isLock); return true;
            case HostFuncId::ArgIsLink:      storeBool(ad.isLink); return true;
            case HostFuncId::ArgIsProvided:  storeBool(ad.isProvided); return true;
            case HostFuncId::ArgHasDefault:  storeBool(ad.defaultTplHandle.has_value()); return true;
            case HostFuncId::ArgMemoryColor: baseRegs[0] = enumVal(procMod.memoryColorEnumGlobalBase, paramModeToOrd(ad.mode)); return true;
            case HostFuncId::ArgSelect:
            case HostFuncId::ArgSelectZero:
            case HostFuncId::ArgSet:
            case HostFuncId::ArgSetZero:     baseRegs[0] = 0u; return true;
            default: break;
        }
    }

    if (thPtr->handleKind == HandleKind::MethodBuilder && thPtr->methodBuilder) {
        auto mb = thPtr->methodBuilder;
        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::MethodBuilderSetName:         mb->name = std::string(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetAccess:       mb->accessModifier = accessToString(readEnumOrd(argRegs[0], heap)); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetReturnType:   mb->returnType = static_cast<sema::TypeID>(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetUnifier:      mb->unifier = std::string(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetNoGc:         mb->isNoGc = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetLock:         mb->isLock = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetClassManage:  mb->isClassManage = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetLazy:         mb->isLazy = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetAsync:        mb->isAsync = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetEmbody:       mb->isEmbody = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetAutoProviding:mb->isAutoProviding = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderSetOverrideFor:  mb->overrideFor = static_cast<sema::TypeID>(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderRequirePhases: {
                ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
                if (arr) {
                    const uint64_t* data = heap.arrayData(arr);
                    for (size_t i = 0; i < arr->length; ++i) {
                        mb->requiredPhases.emplace_back(StringFrame::loadFromSlots(data + i * ir::kStringSlots).view());
                    }
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::MethodBuilderAppendArgs: {
                ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
                if (arr) {
                    const uint64_t* data = heap.arrayData(arr);
                    for (size_t i = 0; i < arr->length; ++i) mb->argHandles.push_back(data[i]);
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::MethodBuilderAddArg:     mb->argHandles.push_back(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderAddRequire: mb->requireTpls.push_back(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderAddEnsure:  mb->ensureTpls.push_back(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderAddDefer:   mb->defers.emplace_back(static_cast<frontend::DeferKind>(readEnumOrd(argRegs[0], heap)), argRegs[1]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderAddMark: {
                const sema::TypeID mt = static_cast<sema::TypeID>(argRegs[0]);
                mb->markTypes.push_back(mt);
                if (semaCtx) {
                    if (auto* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
                        PendingMarkSpec spec;
                        spec.markType = mt;
                        spec.kebabName = sema::pascalToKebab(mCls->decl->name);
                        mb->markSpecs.push_back(std::move(spec));
                    }
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::MethodBuilderAddMarkObj: {
                PendingMarkSpec spec = extractPendingMarkFromObj(argRegs[0], semaCtx, procMod, heap);
                if (!spec.kebabName.empty()) {
                    mb->markTypes.push_back(spec.markType);
                    mb->markSpecs.push_back(std::move(spec));
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::MethodBuilderBody:       mb->bodyTplHandle = argRegs[0]; baseRegs[0] = selfRaw; return true;
            case HostFuncId::MethodBuilderBuild: {
                if (!semaCtx) { baseRegs[0] = 0; return true; }
                auto pm = std::make_shared<PendingMethodData>();
                pm->ownerCls = mb->ownerCls;
                auto decl = std::make_unique<frontend::MethodDecl>();
                decl->name = semaCtx->internString(mb->name);
                decl->accessModifier = semaCtx->internString(mb->accessModifier);
                decl->isClassManage = mb->isClassManage;
                decl->isLock = mb->isLock;
                decl->isEmbody = mb->isEmbody;
                decl->isAsync = mb->isAsync;
                decl->isLazy = mb->isLazy;
                if (mb->overrideFor) {
                    decl->isOverride = true;
                    if (auto* bCls = semaCtx->findClassByType(*mb->overrideFor); bCls && bCls->decl) {
                        decl->overrideQualifier = bCls->decl->name;
                    }
                }
                for (const auto& ph : mb->requiredPhases) decl->requiredPhases.push_back(semaCtx->internString(ph));
                decl->body = frontend::makeStmt(diagSpan, frontend::BlockStmt{});

                pm->sig.uniqueId = semaCtx->nextMethodUid++;
                pm->sig.decl = decl.get();
                pm->sig.ownerClass = (mb->ownerCls && mb->ownerCls->decl) ? mb->ownerCls->decl->name : std::string_view{};
                pm->sig.name = decl->name;
                pm->sig.accessModifier = mb->accessModifier;
                pm->sig.unifier = semaCtx->internString(mb->unifier);
                pm->sig.isLock = mb->isLock;
                pm->sig.isEmbody = mb->isEmbody;
                pm->sig.isNoGc = mb->isNoGc || (mb->ownerCls && mb->ownerCls->isNoGc);
                pm->sig.isClassManage = mb->isClassManage;
                pm->sig.isLazy = mb->isLazy;
                pm->sig.isAutoProviding = mb->isAutoProviding;
                pm->sig.overrideQualifier = decl->overrideQualifier;
                if (mb->returnType) {
                    pm->sig.returnType = *mb->returnType;
                    pm->sig.inferReturnType = false;
                } else {
                    pm->sig.returnType = sema::kNoneType;
                    pm->sig.inferReturnType = true;
                }
                pm->markSpecs = mb->markSpecs;
                for (const sema::TypeID mt : mb->markTypes) {
                    if (auto* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
                        pm->sig.appliedMarks.push_back(sema::pascalToKebab(mCls->decl->name));
                    }
                }
                pm->decl = std::move(decl);
                pm->argHandles = mb->argHandles;
                pm->requireTpls = mb->requireTpls;
                pm->ensureTpls = mb->ensureTpls;
                pm->defers = mb->defers;
                pm->bodyTplHandle = mb->bodyTplHandle;

                TargetHandle outH;
                outH.handleKind = HandleKind::PendingMethod;
                outH.pendingMethod = std::move(pm);
                baseRegs[0] = st.allocHandle(std::move(outH));
                return true;
            }
            default: break;
        }
    }

    if (thPtr->handleKind == HandleKind::FieldBuilder && thPtr->fieldBuilder) {
        auto fb = thPtr->fieldBuilder;
        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::FieldBuilderSetName:        fb->name = std::string(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderSetType:        fb->type = static_cast<sema::TypeID>(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderSetAccess:      fb->accessModifier = accessToString(readEnumOrd(argRegs[0], heap)); baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderSetMemoryColor: fb->memoryColor = ordToMemoryColor(readEnumOrd(argRegs[0], heap)); baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderSetLock:        fb->isLock = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderSetEmbody:      fb->isEmbody = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderSetClassManage: fb->isClassManage = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderSetInitializer: fb->initTplHandle = argRegs[0]; baseRegs[0] = selfRaw; return true;
            case HostFuncId::FieldBuilderAliasTo: {
                fb->isChain = true;
                if (auto* bCls = semaCtx ? semaCtx->findClassByType(static_cast<sema::TypeID>(argRegs[0])) : nullptr; bCls && bCls->decl) {
                    fb->chainBase = std::string(bCls->decl->name);
                }
                fb->chainField = std::string(StringFrame::loadFromSlots(argRegs + 1).view());
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::FieldBuilderAddMark: {
                const sema::TypeID mt = static_cast<sema::TypeID>(argRegs[0]);
                fb->markTypes.push_back(mt);
                if (semaCtx) {
                    if (auto* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
                        PendingMarkSpec spec;
                        spec.markType = mt;
                        spec.kebabName = sema::pascalToKebab(mCls->decl->name);
                        fb->markSpecs.push_back(std::move(spec));
                    }
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::FieldBuilderAddMarkObj: {
                PendingMarkSpec spec = extractPendingMarkFromObj(argRegs[0], semaCtx, procMod, heap);
                if (!spec.kebabName.empty()) {
                    fb->markTypes.push_back(spec.markType);
                    fb->markSpecs.push_back(std::move(spec));
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::FieldBuilderBuild: {
                if (!semaCtx) { baseRegs[0] = 0; return true; }
                auto pf = std::make_shared<PendingFieldData>();
                pf->ownerCls = fb->ownerCls;
                auto decl = std::make_unique<frontend::FieldDecl>();
                decl->name = semaCtx->internString(fb->name);
                decl->accessModifier = semaCtx->internString(fb->accessModifier);
                decl->isClassManage = fb->isClassManage;
                decl->isLock = fb->isLock;
                decl->isEmbody = fb->isEmbody;
                decl->isChain = fb->isChain;

                pf->sig.decl = decl.get();
                pf->sig.name = decl->name;
                pf->sig.type = fb->type;
                pf->sig.accessModifier = fb->accessModifier;
                pf->sig.memoryColor = fb->memoryColor;
                pf->sig.isLock = fb->isLock;
                pf->sig.isEmbody = fb->isEmbody;
                pf->sig.isClassManage = fb->isClassManage;
                pf->sig.isChain = fb->isChain;
                if (fb->isChain) {
                    pf->sig.chainTargetBase = semaCtx->internString(fb->chainBase);
                    pf->sig.chainTargetField = semaCtx->internString(fb->chainField);
                }
                pf->markSpecs = fb->markSpecs;
                for (const sema::TypeID mt : fb->markTypes) {
                    if (auto* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
                        pf->sig.appliedMarks.push_back(sema::pascalToKebab(mCls->decl->name));
                    }
                }
                pf->decl = std::move(decl);
                pf->initTplHandle = fb->initTplHandle;

                TargetHandle outH;
                outH.handleKind = HandleKind::PendingField;
                outH.pendingField = std::move(pf);
                baseRegs[0] = st.allocHandle(std::move(outH));
                return true;
            }
            default: break;
        }
    }

    if (thPtr->handleKind == HandleKind::CtorBuilder && thPtr->ctorBuilder) {
        auto cb = thPtr->ctorBuilder;
        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::CtorBuilderSetAccess:       cb->accessModifier = accessToString(readEnumOrd(argRegs[0], heap)); baseRegs[0] = selfRaw; return true;
            case HostFuncId::CtorBuilderSetUnifier:      cb->unifier = std::string(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::CtorBuilderSetNoGc:         cb->isNoGc = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::CtorBuilderSetClassManage:  cb->isClassManage = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::CtorBuilderAppendArgs: {
                ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
                if (arr) {
                    const uint64_t* data = heap.arrayData(arr);
                    for (size_t i = 0; i < arr->length; ++i) cb->argHandles.push_back(data[i]);
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::CtorBuilderAddArg:           cb->argHandles.push_back(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::CtorBuilderAddRequire:       cb->requireTpls.push_back(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::CtorBuilderConstructBase:
                cb->baseConstructs.push_back(CtorBuilderData::BaseConstruct{.baseType = static_cast<sema::TypeID>(argRegs[0]), .argTplHandles = {}});
                baseRegs[0] = selfRaw;
                return true;
            case HostFuncId::CtorBuilderConstructBaseArgs: {
                CtorBuilderData::BaseConstruct bc;
                bc.baseType = static_cast<sema::TypeID>(argRegs[0]);
                ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[1]));
                if (arr) {
                    const uint64_t* data = heap.arrayData(arr);
                    for (size_t i = 0; i < arr->length; ++i) bc.argTplHandles.push_back(data[i]);
                }
                cb->baseConstructs.push_back(std::move(bc));
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::CtorBuilderBody: cb->bodyTplHandle = argRegs[0]; baseRegs[0] = selfRaw; return true;
            case HostFuncId::CtorBuilderBuild: {
                if (!semaCtx) { baseRegs[0] = 0; return true; }
                auto pm = std::make_shared<PendingMethodData>();
                pm->ownerCls = cb->ownerCls;
                auto decl = std::make_unique<frontend::MethodDecl>();
                decl->name = "constructor";
                decl->isConstructor = true;
                decl->isClassManage = cb->isClassManage;
                decl->accessModifier = semaCtx->internString(cb->accessModifier);
                decl->body = frontend::makeStmt(diagSpan, frontend::BlockStmt{});

                pm->sig.uniqueId = semaCtx->nextMethodUid++;
                pm->sig.decl = decl.get();
                pm->sig.ownerClass = (cb->ownerCls && cb->ownerCls->decl) ? cb->ownerCls->decl->name : std::string_view{};
                pm->sig.name = "constructor";
                pm->sig.accessModifier = cb->accessModifier;
                pm->sig.unifier = semaCtx->internString(cb->unifier);
                pm->sig.isNoGc = cb->isNoGc || (cb->ownerCls && cb->ownerCls->isNoGc);
                pm->sig.isClassManage = cb->isClassManage;
                pm->sig.returnType = sema::kNoneType;
                pm->decl = std::move(decl);
                pm->argHandles = cb->argHandles;
                pm->requireTpls = cb->requireTpls;
                pm->baseConstructs = cb->baseConstructs;
                pm->bodyTplHandle = cb->bodyTplHandle;

                TargetHandle outH;
                outH.handleKind = HandleKind::PendingMethod;
                outH.pendingMethod = std::move(pm);
                baseRegs[0] = st.allocHandle(std::move(outH));
                return true;
            }
            default: break;
        }
    }

    if (thPtr->handleKind == HandleKind::DtorBuilder && thPtr->dtorBuilder) {
        auto db = thPtr->dtorBuilder;
        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::DtorBuilderSetNoGc: db->isNoGc = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::DtorBuilderBody:    db->bodyTplHandle = argRegs[0]; baseRegs[0] = selfRaw; return true;
            case HostFuncId::DtorBuilderBuild: {
                if (!semaCtx) { baseRegs[0] = 0; return true; }
                auto pm = std::make_shared<PendingMethodData>();
                pm->ownerCls = db->ownerCls;
                auto decl = std::make_unique<frontend::MethodDecl>();
                decl->name = "destructor";
                decl->isDestructor = true;
                decl->accessModifier = "public";
                decl->body = frontend::makeStmt(diagSpan, frontend::BlockStmt{});

                pm->sig.uniqueId = semaCtx->nextMethodUid++;
                pm->sig.decl = decl.get();
                pm->sig.ownerClass = (db->ownerCls && db->ownerCls->decl) ? db->ownerCls->decl->name : std::string_view{};
                pm->sig.name = "destructor";
                pm->sig.accessModifier = "public";
                pm->sig.unifier = "0";
                pm->sig.isNoGc = db->isNoGc || (db->ownerCls && db->ownerCls->isNoGc);
                pm->sig.returnType = sema::kNoneType;
                pm->decl = std::move(decl);
                pm->bodyTplHandle = db->bodyTplHandle;

                TargetHandle outH;
                outH.handleKind = HandleKind::PendingMethod;
                outH.pendingMethod = std::move(pm);
                baseRegs[0] = st.allocHandle(std::move(outH));
                return true;
            }
            default: break;
        }
    }

    if (thPtr->handleKind == HandleKind::ClassBuilder && thPtr->classBuilder) {
        auto cb = thPtr->classBuilder;
        switch (static_cast<HostFuncId>(hostId)) {
            case HostFuncId::ClassBuilderSetName:        cb->name = std::string(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderSetNamespace:   cb->ns = std::string(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderSetAccess:      cb->accessModifier = accessToString(readEnumOrd(argRegs[0], heap)); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderSetMemoryColor: cb->memoryColor = ordToMemoryColor(readEnumOrd(argRegs[0], heap)); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderSetSealed:      cb->isSealed = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderSetLock:        cb->isLock = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderSetNoGc:        cb->isNoGc = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderSetPacked:      cb->isPacked = (argRegs[0] != 0); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderAddParent:      cb->parents.push_back(static_cast<sema::TypeID>(argRegs[0])); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderAddContract:    cb->contracts.push_back(static_cast<sema::TypeID>(argRegs[0])); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderAddMark: {
                const sema::TypeID mt = static_cast<sema::TypeID>(argRegs[0]);
                cb->markTypes.push_back(mt);
                if (semaCtx) {
                    if (auto* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
                        PendingMarkSpec spec;
                        spec.markType = mt;
                        spec.kebabName = sema::pascalToKebab(mCls->decl->name);
                        cb->markSpecs.push_back(std::move(spec));
                    }
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::ClassBuilderAddMarkObj: {
                PendingMarkSpec spec = extractPendingMarkFromObj(argRegs[0], semaCtx, procMod, heap);
                if (!spec.kebabName.empty()) {
                    cb->markTypes.push_back(spec.markType);
                    cb->markSpecs.push_back(std::move(spec));
                }
                baseRegs[0] = selfRaw;
                return true;
            }
            case HostFuncId::ClassBuilderAddEnumEntry:   cb->enumEntries.emplace_back(StringFrame::loadFromSlots(argRegs).view()); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderAddField:       cb->fieldHandles.push_back(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderAddMethod:      cb->methodHandles.push_back(argRegs[0]); baseRegs[0] = selfRaw; return true;
            case HostFuncId::ClassBuilderBuild: {
                auto pc = std::make_shared<PendingClassData>();
                pc->spec = *cb;
                TargetHandle outH;
                outH.handleKind = HandleKind::PendingClass;
                outH.pendingClass = std::move(pc);
                baseRegs[0] = st.allocHandle(std::move(outH));
                return true;
            }
            default: break;
        }
    }

    auto registerPendingField = [&](TargetHandle& h) {
        if (!semaCtx || !h.pendingField || h.pendingField->isRegistered) return;
        auto& pf = *h.pendingField;
        sema::ClassSymbol* cls = pf.ownerCls;
        if (!cls || cls->fields.contains(pf.sig.name)) return;
        if (pf.initTplHandle.has_value()) {
            if (const frontend::Expr* ie = instantiateTemplateExpr(st, procMod, semaCtx, *pf.initTplHandle)) {
                pf.decl->initializer = cloneExpr(ie, nullptr, semaCtx, st);
            }
        }
        const std::string_view fname = pf.sig.name;
        const auto pfMarkSpecs = std::move(pf.markSpecs);
        semaCtx->ownedFieldDecls.push_back(std::move(pf.decl));
        auto [fit, finserted] = cls->fields.emplace(fname, std::move(pf.sig));
        cls->fieldOrder.push_back(fname);
        pf.isRegistered = true;
        h.handleKind = HandleKind::Target;
        h.kind = sema::MarkTarget::Field;
        h.classSym = cls;
        h.fieldName = fname;
        h.fieldSym = nullptr;
        for (const auto& ms : pfMarkSpecs) {
            applyDynamicPendingMark(semaCtx, ms, diagSpan, sema::MarkTarget::Field, cls, &fit->second, nullptr, nullptr);
        }
    };

    auto registerPendingMethod = [&](TargetHandle& h) {
        if (!semaCtx || !h.pendingMethod || h.pendingMethod->isRegistered) return;
        auto& pm = *h.pendingMethod;
        sema::ClassSymbol* cls = pm.ownerCls;
        if (!cls) return;
        pm.sig.ownerClass = cls->decl ? cls->decl->name : std::string_view{};

        for (const uint64_t ah : pm.argHandles) {
            if (TargetHandle* aTh = st.getHandle(ah); aTh && aTh->argData) {
                pm.sig.params.push_back(makeParamSigFromArg(semaCtx, procMod, st, cls, pm.sig.params, *aTh->argData));
            }
        }
        for (const uint64_t rt : pm.requireTpls) {
            if (const frontend::Expr* re = instantiateTemplateExpr(st, procMod, semaCtx, rt)) {
                pm.sig.generatedRequires.push_back(re);
            }
        }
        for (const uint64_t et : pm.ensureTpls) {
            if (const frontend::Expr* ee = instantiateTemplateExpr(st, procMod, semaCtx, et)) {
                pm.sig.generatedEnsures.push_back(ee);
            }
        }
        for (const auto& [dk, dt] : pm.defers) {
            if (const frontend::Stmt* ds = instantiateTemplateBlock(st, procMod, semaCtx, dt, diagSpan)) {
                auto df = std::make_unique<frontend::DeferStmt>(frontend::DeferStmt{
                    .kind = dk,
                    .body = cloneStmt(ds, nullptr, semaCtx, st)
                });
                auto stPtr = frontend::makeStmt(diagSpan, std::move(*df));
                pm.sig.generatedDefers.push_back(&std::get<frontend::DeferStmt>(stPtr->node));
                semaCtx->ownedStmts.push_back(std::move(stPtr));
            }
        }
        for (const auto& bc : pm.baseConstructs) {
            if (const sema::ClassSymbol* bSym = semaCtx->findClassByType(bc.baseType); bSym && bSym->decl) {
                frontend::ConstructStmt cs;
                cs.baseName = bSym->decl->name;
                for (const uint64_t at : bc.argTplHandles) {
                    if (const frontend::Expr* ae = instantiateTemplateExpr(st, procMod, semaCtx, at)) {
                        cs.args.push_back(frontend::CallArg{.name = std::nullopt, .value = cloneExpr(ae, nullptr, semaCtx, st)});
                    }
                }
                auto stPtr = frontend::makeStmt(diagSpan, std::move(cs));
                pm.sig.generatedConstructs.push_back(&std::get<frontend::ConstructStmt>(stPtr->node));
                semaCtx->ownedStmts.push_back(std::move(stPtr));
            }
        }
        if (pm.bodyTplHandle.has_value()) {
            const bool wrapRet = (pm.sig.returnType != sema::kNoneType);
            if (const frontend::Stmt* bs = instantiateTemplateBlock(st, procMod, semaCtx, *pm.bodyTplHandle, diagSpan, wrapRet)) {
                pm.sig.generatedPrepends.push_back(bs);
            }
        }

        const auto pmMarkSpecs = std::move(pm.markSpecs);
        const auto pmArgHandles = pm.argHandles;
        semaCtx->ownedMethodDecls.push_back(std::move(pm.decl));
        const size_t newIdx = cls->methods.size();
        cls->addGeneratedMethod(std::move(pm.sig));
        pm.isRegistered = true;
        h.handleKind = HandleKind::Target;
        h.kind = sema::MarkTarget::Method;
        h.classSym = cls;
        h.methodIdx = newIdx;
        for (const auto& ms : pmMarkSpecs) {
            applyDynamicPendingMark(semaCtx, ms, diagSpan, sema::MarkTarget::Method, cls, nullptr, &cls->methods[newIdx], nullptr);
        }
        for (size_t pi = 0; pi < pmArgHandles.size() && pi < cls->methods[newIdx].params.size(); ++pi) {
            if (TargetHandle* aTh = st.getHandle(pmArgHandles[pi]); aTh && aTh->argData) {
                for (const auto& pms : aTh->argData->markSpecs) {
                    applyDynamicPendingMark(semaCtx, pms, diagSpan, sema::MarkTarget::Param, cls, nullptr, &cls->methods[newIdx], &cls->methods[newIdx].params[pi]);
                }
            }
        }
    };

    auto registerPendingClass = [&](TargetHandle& h) {
        if (!semaCtx || !h.pendingClass || h.pendingClass->isRegistered) return;
        auto& pc = *h.pendingClass;
        const auto& sp = pc.spec;
        if (sp.name.empty()) return;

        const std::string fqn = sp.ns.empty() ? sp.name : (sp.ns + "." + sp.name);
        if (semaCtx->classes.contains(fqn)) return;

        auto cDecl = std::make_unique<frontend::ClassDecl>();
        cDecl->name = semaCtx->internString(sp.name);
        cDecl->accessModifier = semaCtx->internString(sp.accessModifier);
        cDecl->isFrame = sp.isFrame;
        cDecl->isContract = sp.isContract;
        cDecl->isLambdaContract = sp.isLambdaContract;
        cDecl->isTemplate = sp.isTemplate;
        cDecl->isEnum = sp.isEnum;
        cDecl->isSealed = sp.isSealed;
        cDecl->isLock = sp.isLock;

        sema::TypeKind tk = sema::TypeKind::Class;
        if (sp.isFrame) tk = sema::TypeKind::Frame;
        else if (sp.isContract) tk = sema::TypeKind::Contract;
        else if (sp.isTemplate) tk = sema::TypeKind::Template;
        else if (sp.isEnum) tk = sema::TypeKind::Enum;

        const sema::TypeID tid = semaCtx->types.registerNominal(cDecl->name, tk, cDecl.get(), fqn);
        semaCtx->typeIdToFqn.emplace(tid, fqn);
        semaCtx->declToFqn.emplace(cDecl.get(), fqn);

        sema::ClassSymbol sym;
        sym.typeId = tid;
        sym.decl = cDecl.get();
        sym.namespaceName = sp.ns;
        sym.fqn = fqn;
        sym.accessModifier = sp.accessModifier;
        sym.classMemoryColor = sp.memoryColor;
        sym.isFrame = sp.isFrame;
        sym.isContract = sp.isContract;
        sym.isLambdaContract = sp.isLambdaContract;
        sym.isTemplate = sp.isTemplate;
        sym.isEnum = sp.isEnum;
        sym.isSealed = sp.isSealed;
        sym.isLock = sp.isLock;
        sym.isNoGc = sp.isNoGc;
        sym.isPacked = sp.isPacked;
        for (const sema::TypeID pt : sp.parents) sym.bases.push_back(pt);
        for (const sema::TypeID ct : sp.contracts) sym.bases.push_back(ct);
        for (const sema::TypeID mt : sp.markTypes) {
            if (auto* mCls = semaCtx->findClassByType(mt); mCls && mCls->decl) {
                sym.appliedMarks.push_back(sema::pascalToKebab(mCls->decl->name));
            }
        }
        if (sp.isEnum) {
            sym.fields.emplace("ordinal", sema::FieldSig{.name = "ordinal", .type = sema::kIntType, .isLock = true});
            sym.fields.emplace("name", sema::FieldSig{.name = "name", .type = sema::kStringType, .isLock = true});
            sym.fieldOrder.push_back("ordinal");
            sym.fieldOrder.push_back("name");
            for (const auto& en : sp.enumEntries) {
                const std::string_view enSv = semaCtx->internString(en);
                cDecl->enumEntries.push_back(frontend::EnumEntryDecl{.span = diagSpan, .name = enSv});
                sym.fields.emplace(enSv, sema::FieldSig{
                    .name = enSv, .type = tid, .isLock = true, .isClassManage = true
                });
            }
        }

        semaCtx->ownedClassDecls.push_back(std::move(cDecl));
        auto [it, inserted] = semaCtx->classes.emplace(fqn, std::move(sym));
        sema::ClassSymbol* clsPtr = &it->second;
        semaCtx->generatedClasses.push_back(clsPtr);

        for (const uint64_t fh : sp.fieldHandles) {
            if (TargetHandle* fTh = st.getHandle(fh); fTh && fTh->handleKind == HandleKind::PendingField && fTh->pendingField) {
                fTh->pendingField->ownerCls = clsPtr;
                registerPendingField(*fTh);
            }
        }
        for (const uint64_t mh : sp.methodHandles) {
            if (TargetHandle* mTh = st.getHandle(mh); mTh && mTh->handleKind == HandleKind::PendingMethod && mTh->pendingMethod) {
                mTh->pendingMethod->ownerCls = clsPtr;
                registerPendingMethod(*mTh);
            }
        }

        pc.isRegistered = true;
        h.handleKind = HandleKind::Target;
        h.kind = sp.isFrame ? sema::MarkTarget::Frame
               : (sp.isContract ? sema::MarkTarget::Contract
               : (sp.isEnum ? sema::MarkTarget::Enum : sema::MarkTarget::Class));
        h.classSym = clsPtr;
        for (const auto& ms : sp.markSpecs) {
            applyDynamicPendingMark(semaCtx, ms, diagSpan, h.kind, clsPtr, nullptr, nullptr, nullptr);
        }
    };

    if (thPtr->handleKind == HandleKind::PendingField) {
        if (static_cast<HostFuncId>(hostId) == HostFuncId::FieldRegister) {
            registerPendingField(*thPtr);
            baseRegs[0] = selfRaw;
            return true;
        }
    }
    if (thPtr->handleKind == HandleKind::PendingMethod) {
        if (static_cast<HostFuncId>(hostId) == HostFuncId::MethodRegister) {
            registerPendingMethod(*thPtr);
            baseRegs[0] = selfRaw;
            return true;
        }
    }
    if (thPtr->handleKind == HandleKind::PendingClass) {
        if (static_cast<HostFuncId>(hostId) == HostFuncId::ClassRegister) {
            registerPendingClass(*thPtr);
            baseRegs[0] = selfRaw;
            return true;
        }
    }

    const TargetHandle th = *thPtr;
    sema::FieldSig* fSym = th.resolveField();
    sema::MethodSig* mSym = th.resolveMethod();
    sema::ParamSig* pSym = th.resolveParam();

    switch (static_cast<HostFuncId>(hostId)) {
        case HostFuncId::TargetKind:
            storeStr(sema::markTargetName(th.kind));
            return true;
        case HostFuncId::TargetGetName: {
            std::string_view name;
            if (th.localSym)                           name = th.localSym->name;
            else if (pSym)                             name = pSym->name;
            else if (fSym)                             name = fSym->name;
            else if (mSym)                             name = mSym->name;
            else if (th.classSym && th.classSym->decl) name = th.classSym->decl->name;
            storeStr(name);
            return true;
        }
        case HostFuncId::TargetMarkCount:
            storeInt(static_cast<int64_t>(markCount));
            return true;
        case HostFuncId::TargetMarkIndex:
            storeInt(static_cast<int64_t>(markIndex));
            return true;
        case HostFuncId::TargetHasMark:
        case HostFuncId::TargetHasMarkClass: {
            const std::string mKey = (static_cast<HostFuncId>(hostId) == HostFuncId::TargetHasMarkClass)
                ? resolveMarkNameFromClass(argRegs[0])
                : std::string(StringFrame::loadFromSlots(argRegs).view());
            bool found = false;
            if (th.localSym)       found = hasMarkIn(th.localSym->appliedMarks, mKey);
            else if (pSym)         found = hasMarkIn(pSym->appliedMarks, mKey);
            else if (fSym)         found = hasMarkIn(fSym->appliedMarks, mKey);
            else if (mSym)         found = hasMarkIn(mSym->appliedMarks, mKey);
            else if (th.classSym)  found = hasMarkIn(th.classSym->appliedMarks, mKey);
            storeBool(found);
            return true;
        }
        case HostFuncId::TargetGetMarkStr:
        case HostFuncId::TargetGetMarkClass: {
            const std::string mKey = sema::pascalToKebab(
                (static_cast<HostFuncId>(hostId) == HostFuncId::TargetGetMarkClass)
                    ? resolveMarkNameFromClass(argRegs[0])
                    : std::string(StringFrame::loadFromSlots(argRegs).view()));
            const std::vector<std::string>* names = nullptr;
            const std::vector<const frontend::Mark*>* asts = nullptr;
            if (th.localSym)      { names = &th.localSym->appliedMarks; asts = &th.localSym->appliedMarkAsts; }
            else if (pSym)        { names = &pSym->appliedMarks; asts = &pSym->appliedMarkAsts; }
            else if (fSym)        { names = &fSym->appliedMarks; asts = &fSym->appliedMarkAsts; }
            else if (mSym)        { names = &mSym->appliedMarks; asts = &mSym->appliedMarkAsts; }
            else if (th.classSym) { names = &th.classSym->appliedMarks; asts = &th.classSym->appliedMarkAsts; }
            uint64_t outObj = 0u;
            if (names && asts && semaCtx) {
                for (size_t i = 0; i < names->size() && i < asts->size(); ++i) {
                    if ((*names)[i] == mKey && (*asts)[i]) {
                        for (const auto& [fqn, csym] : semaCtx->classes) {
                            if (csym.isMark && csym.decl && sema::pascalToKebab(csym.decl->name) == mKey) {
                                ObjectHeader* mo = materializeMarkObject(*(*asts)[i], csym.decl->name, *semaCtx, procMod, heap);
                                outObj = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mo));
                                break;
                            }
                        }
                        break;
                    }
                }
            }
            baseRegs[0] = outObj;
            return true;
        }
        case HostFuncId::TargetGetMarks:
        case HostFuncId::TargetGetMarksClass: {
            const std::string filterKey = (static_cast<HostFuncId>(hostId) == HostFuncId::TargetGetMarksClass)
                ? sema::pascalToKebab(resolveMarkNameFromClass(argRegs[0]))
                : std::string{};
            const std::vector<std::string>* names = nullptr;
            const std::vector<const frontend::Mark*>* asts = nullptr;
            if (th.localSym)      { names = &th.localSym->appliedMarks; asts = &th.localSym->appliedMarkAsts; }
            else if (pSym)        { names = &pSym->appliedMarks; asts = &pSym->appliedMarkAsts; }
            else if (fSym)        { names = &fSym->appliedMarks; asts = &fSym->appliedMarkAsts; }
            else if (mSym)        { names = &mSym->appliedMarks; asts = &mSym->appliedMarkAsts; }
            else if (th.classSym) { names = &th.classSym->appliedMarks; asts = &th.classSym->appliedMarkAsts; }
            std::vector<uint64_t> objs;
            if (names && asts && semaCtx) {
                for (size_t i = 0; i < names->size() && i < asts->size(); ++i) {
                    if (!filterKey.empty() && (*names)[i] != filterKey) continue;
                    if (!(*asts)[i]) continue;
                    for (const auto& [fqn, csym] : semaCtx->classes) {
                        if (csym.isMark && csym.decl && sema::pascalToKebab(csym.decl->name) == (*names)[i]) {
                            if (ObjectHeader* mo = materializeMarkObject(*(*asts)[i], csym.decl->name, *semaCtx, procMod, heap)) {
                                objs.push_back(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mo)));
                            }
                            break;
                        }
                    }
                }
            }
            return storeU64Arr(objs, true);
        }
        case HostFuncId::TargetReportError: {
            const StringFrame msg = StringFrame::loadFromSlots(argRegs);
            if (reportError) reportError(std::string(msg.view()), diagSpan);
            return true;
        }
        case HostFuncId::TargetReportWarning: {
            const StringFrame msg = StringFrame::loadFromSlots(argRegs);
            if (reportWarning) reportWarning(std::string(msg.view()), diagSpan);
            return true;
        }

        case HostFuncId::ProjectClassCount: {
            int64_t cnt = 0;
            if (semaCtx) {
                for (auto& [fqn, cls] : semaCtx->classes) {
                    if (cls.namespaceName == "kinet.core" || cls.isMark || cls.isMarkProcessor) continue;
                    ++cnt;
                }
            }
            storeInt(cnt);
            return true;
        }
        case HostFuncId::ProjectGetClasses: {
            std::vector<uint64_t> ids;
            if (semaCtx) {
                for (auto& [fqn, cls] : semaCtx->classes) {
                    if (cls.namespaceName == "kinet.core" || cls.isMark || cls.isMarkProcessor) continue;
                    ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Class, .classSym = &cls}));
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ProjectFindClass: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            uint64_t res = 0u;
            if (semaCtx) {
                if (auto cit = semaCtx->classes.find(sf.view()); cit != semaCtx->classes.end()) {
                    res = st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Class, .classSym = &cit->second});
                } else {
                    for (auto& [fqn, cls] : semaCtx->classes) {
                        if (cls.decl && cls.decl->name == sf.view()) {
                            res = st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Class, .classSym = &cls});
                            break;
                        }
                    }
                }
            }
            baseRegs[0] = res;
            return true;
        }
        case HostFuncId::ProjectClassesWithMark:
        case HostFuncId::ProjectClassesWithMarkClass: {
            const std::string key = (static_cast<HostFuncId>(hostId) == HostFuncId::ProjectClassesWithMarkClass)
                ? resolveMarkNameFromClass(argRegs[0])
                : std::string(StringFrame::loadFromSlots(argRegs).view());
            std::vector<uint64_t> ids;
            if (semaCtx) {
                for (auto& [fqn, cls] : semaCtx->classes) {
                    if (cls.namespaceName == "kinet.core" || cls.isMark || cls.isMarkProcessor) continue;
                    if (hasMarkIn(cls.appliedMarks, key)) {
                        ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Class, .classSym = &cls}));
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ProjectSubtypesOf: {
            const sema::TypeID baseTid = static_cast<sema::TypeID>(argRegs[0]);
            std::vector<uint64_t> ids;
            if (semaCtx && baseTid != 0) {
                for (auto& [fqn, cls] : semaCtx->classes) {
                    if (cls.namespaceName == "kinet.core" || cls.isMark || cls.isMarkProcessor) continue;
                    if (cls.typeId == baseTid) continue;
                    if (std::find(cls.bases.begin(), cls.bases.end(), baseTid) != cls.bases.end()) {
                        ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Class, .classSym = &cls}));
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ProjectClassBuilder:
        case HostFuncId::ProjectFrameBuilder:
        case HostFuncId::ProjectContractBuilder:
        case HostFuncId::ProjectLambdaContractBuilder:
        case HostFuncId::ProjectTemplateBuilder:
        case HostFuncId::ProjectEnumBuilder: {
            TargetHandle ch;
            ch.handleKind = HandleKind::ClassBuilder;
            ch.classBuilder = std::make_shared<ClassBuilderData>();
            const auto hf = static_cast<HostFuncId>(hostId);
            if (hf == HostFuncId::ProjectFrameBuilder) ch.classBuilder->isFrame = true;
            else if (hf == HostFuncId::ProjectContractBuilder) ch.classBuilder->isContract = true;
            else if (hf == HostFuncId::ProjectLambdaContractBuilder) { ch.classBuilder->isContract = true; ch.classBuilder->isLambdaContract = true; }
            else if (hf == HostFuncId::ProjectTemplateBuilder) ch.classBuilder->isTemplate = true;
            else if (hf == HostFuncId::ProjectEnumBuilder) ch.classBuilder->isEnum = true;
            baseRegs[0] = st.allocHandle(std::move(ch));
            return true;
        }

        case HostFuncId::TargetIsClass:               storeBool(isClassLikeTarget(th.kind)); return true;
        case HostFuncId::TargetIsField:               storeBool(th.kind == sema::MarkTarget::Field); return true;
        case HostFuncId::TargetIsMethod:              storeBool(th.kind == sema::MarkTarget::Method); return true;
        case HostFuncId::TargetIsParam:               storeBool(th.kind == sema::MarkTarget::Param); return true;
        case HostFuncId::TargetIsVar:                 storeBool(th.kind == sema::MarkTarget::Var); return true;
        case HostFuncId::TargetIsStmt:                storeBool(isStmtLikeTarget(th.kind)); return true;
        case HostFuncId::TargetIsLockable:            storeBool(matchesExpectedTargetClass("LockableCompileTarget", th.kind)); return true;
        case HostFuncId::TargetIsClassManageable:     storeBool(matchesExpectedTargetClass("ClassManageableCompileTarget", th.kind)); return true;
        case HostFuncId::TargetIsNoGcCapable:         storeBool(matchesExpectedTargetClass("NoGcCompileTarget", th.kind)); return true;
        case HostFuncId::TargetIsCheckRequireCapable: storeBool(matchesExpectedTargetClass("CheckRequireCompileTarget", th.kind)); return true;
        case HostFuncId::TargetIsAsyncThreadCapable:  storeBool(matchesExpectedTargetClass("AsyncThreadCompileTarget", th.kind)); return true;

        case HostFuncId::ContractIsLock:
            if (th.localSym)      storeBool(th.localSym->isLock);
            else if (pSym)        storeBool(pSym->isLock);
            else if (fSym)        storeBool(fSym->isLock);
            else if (mSym)        storeBool(mSym->isLock);
            else if (th.classSym) storeBool(th.classSym->isLock);
            else                  storeBool(false);
            return true;
        case HostFuncId::ContractSetLock: {
            const bool val = (argRegs[0] != 0);
            if (th.localSym)      th.localSym->isLock = val;
            else if (pSym)        pSym->isLock = val;
            else if (fSym)        fSym->isLock = val;
            else if (mSym)        mSym->isLock = val;
            else if (th.classSym) th.classSym->isLock = val;
            return true;
        }
        case HostFuncId::ContractIsClassManage:
            if (fSym)      storeBool(fSym->isClassManage);
            else if (mSym) storeBool(mSym->isClassManage);
            else           storeBool(false);
            return true;
        case HostFuncId::ContractSetClassManage: {
            const bool val = (argRegs[0] != 0);
            if (fSym)      fSym->isClassManage = val;
            else if (mSym) mSym->isClassManage = val;
            return true;
        }
        case HostFuncId::ContractIsNoGc:
            if (mSym)             storeBool(mSym->isNoGc);
            else if (th.classSym) storeBool(th.classSym->isNoGc);
            else                  storeBool(false);
            return true;
        case HostFuncId::ContractSetNoGc: {
            const bool val = (argRegs[0] != 0);
            if (mSym)             mSym->isNoGc = val;
            else if (th.classSym) th.classSym->isNoGc = val;
            return true;
        }
        case HostFuncId::ContractIsCheckRequired:
            if (th.localSym)      storeBool(th.localSym->isCheckRequired);
            else if (th.classSym) storeBool(th.classSym->isCheckRequired);
            else                  storeBool(false);
            return true;
        case HostFuncId::ContractSetCheckRequired: {
            const bool val = (argRegs[0] != 0);
            if (th.localSym)      th.localSym->isCheckRequired = val;
            else if (th.classSym) th.classSym->isCheckRequired = val;
            return true;
        }
        case HostFuncId::ContractIsAsyncThreadApplicate:
            if (pSym)      storeBool(pSym->isAsyncThreadApplicate);
            else if (mSym) storeBool(mSym->isAsyncThreadApplicate);
            else           storeBool(false);
            return true;
        case HostFuncId::ContractSetAsyncThreadApplicate: {
            const bool val = (argRegs[0] != 0);
            if (pSym)      pSym->isAsyncThreadApplicate = val;
            else if (mSym) mSym->isAsyncThreadApplicate = val;
            return true;
        }

        case HostFuncId::ClassAsClass:
            baseRegs[0] = th.classSym ? static_cast<uint64_t>(th.classSym->typeId) : 0u;
            return true;
        case HostFuncId::ClassFqn:
            storeStr(th.classSym ? std::string_view(th.classSym->fqn) : std::string_view{});
            return true;
        case HostFuncId::ClassNamespace:
            storeStr(th.classSym ? std::string_view(th.classSym->namespaceName) : std::string_view{});
            return true;
        case HostFuncId::TypeAccess:
            baseRegs[0] = enumVal(procMod.accessEnumGlobalBase, th.classSym ? stringToAccessOrd(th.classSym->accessModifier) : 0u);
            return true;
        case HostFuncId::ClassIsContract:      storeBool(th.classSym && th.classSym->isContract); return true;
        case HostFuncId::ClassIsEnum:          storeBool(th.classSym && th.classSym->isEnum); return true;
        case HostFuncId::ClassIsFrame:         storeBool(th.classSym && th.classSym->isFrame); return true;
        case HostFuncId::ClassIsSealed:        storeBool(th.classSym && th.classSym->isSealed); return true;
        case HostFuncId::ClassIsAbstract:      storeBool(th.classSym && th.classSym->isAbstract); return true;
        case HostFuncId::ClassIsLock:          storeBool(th.classSym && th.classSym->isLock); return true;
        case HostFuncId::ClassIsNoGc:          storeBool(th.classSym && th.classSym->isNoGc); return true;
        case HostFuncId::ClassIsCheckRequired: storeBool(th.classSym && th.classSym->isCheckRequired); return true;
        case HostFuncId::ClassIsPacked:        storeBool(th.classSym && th.classSym->isPacked); return true;
        case HostFuncId::TypeIsPrimitive:      storeBool(false); return true;
        case HostFuncId::TypeSizeOf:           storeInt(th.classSym && th.classSym->isPacked ? static_cast<int64_t>(th.classSym->packedByteSize) : 0); return true;
        case HostFuncId::ClassFieldCount:      storeInt(th.classSym ? static_cast<int64_t>(th.classSym->fields.size()) : 0); return true;
        case HostFuncId::ClassMethodCount:     storeInt(th.classSym ? static_cast<int64_t>(th.classSym->methods.size()) : 0); return true;
        case HostFuncId::ClassGetFields: {
            std::vector<uint64_t> ids;
            if (th.classSym) {
                for (const std::string_view fn : th.classSym->fieldOrder) {
                    if (th.classSym->fields.contains(fn)) {
                        ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Field, .classSym = th.classSym, .fieldName = fn}));
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassGetMethods: {
            std::vector<uint64_t> ids;
            if (th.classSym) {
                for (size_t i = 0; i < th.classSym->methods.size(); ++i) {
                    ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Method, .classSym = th.classSym, .methodIdx = i}));
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeConstructors: {
            std::vector<uint64_t> ids;
            if (th.classSym) {
                for (size_t i = 0; i < th.classSym->methods.size(); ++i) {
                    if (th.classSym->methods[i].decl && th.classSym->methods[i].decl->isConstructor) {
                        ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Method, .classSym = th.classSym, .methodIdx = i}));
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeParents: {
            std::vector<uint64_t> ids;
            if (th.classSym && semaCtx) {
                for (sema::TypeID b : th.classSym->bases) {
                    auto* bs = semaCtx->findClassByType(b);
                    if (!bs || !bs->isContract) ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Class, .classSym = const_cast<sema::ClassSymbol*>(bs)}));
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeContracts: {
            std::vector<uint64_t> ids;
            if (th.classSym && semaCtx) {
                for (sema::TypeID b : th.classSym->bases) {
                    auto* bs = semaCtx->findClassByType(b);
                    if (bs && bs->isContract) ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Contract, .classSym = const_cast<sema::ClassSymbol*>(bs)}));
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassHasField: {
            storeBool(th.classSym && th.classSym->hasField(StringFrame::loadFromSlots(argRegs).view()));
            return true;
        }
        case HostFuncId::ClassHasMethod: {
            storeBool(th.classSym && th.classSym->hasMethod(StringFrame::loadFromSlots(argRegs).view()));
            return true;
        }
        case HostFuncId::TypeGetField: {
            const std::string_view fn = StringFrame::loadFromSlots(argRegs).view();
            uint64_t res = 0u;
            if (th.classSym && th.classSym->fields.contains(fn)) {
                res = st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Field, .classSym = th.classSym, .fieldName = th.classSym->fields.find(fn)->first});
            }
            baseRegs[0] = res;
            return true;
        }
        case HostFuncId::TypeGetMethod: {
            const std::string_view mn = StringFrame::loadFromSlots(argRegs).view();
            uint64_t res = 0u;
            if (th.classSym) {
                for (size_t i = 0; i < th.classSym->methods.size(); ++i) {
                    if (th.classSym->methods[i].name == mn) {
                        res = st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Method, .classSym = th.classSym, .methodIdx = i});
                        break;
                    }
                }
            }
            baseRegs[0] = res;
            return true;
        }
        case HostFuncId::TypeGetMethods: {
            const std::string_view mn = StringFrame::loadFromSlots(argRegs).view();
            std::vector<uint64_t> ids;
            if (th.classSym) {
                for (size_t i = 0; i < th.classSym->methods.size(); ++i) {
                    if (th.classSym->methods[i].name == mn) {
                        ids.push_back(st.allocHandle(TargetHandle{.kind = sema::MarkTarget::Method, .classSym = th.classSym, .methodIdx = i}));
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassSetNoGc:         if (th.classSym) th.classSym->isNoGc = (argRegs[0] != 0); return true;
        case HostFuncId::ClassSetLock:         if (th.classSym) th.classSym->isLock = (argRegs[0] != 0); return true;
        case HostFuncId::ClassSetCheckRequired:if (th.classSym) th.classSym->isCheckRequired = (argRegs[0] != 0); return true;
        case HostFuncId::ClassSetPacked:       if (th.classSym) th.classSym->isPacked = (argRegs[0] != 0); return true;
        case HostFuncId::ClassSetSealed:       if (th.classSym) th.classSym->isSealed = (argRegs[0] != 0); return true;
        case HostFuncId::ClassSetAccess:       if (th.classSym) th.classSym->accessModifier = accessToString(readEnumOrd(argRegs[0], heap)); return true;
        case HostFuncId::ClassSetMemoryColor:  if (th.classSym) th.classSym->classMemoryColor = ordToMemoryColor(readEnumOrd(argRegs[0], heap)); return true;
        case HostFuncId::ClassAddMarkClass:
            if (th.classSym) {
                const std::string mk = resolveMarkNameFromClass(argRegs[0]);
                th.classSym->appliedMarks.push_back(mk);
                PendingMarkSpec spec{.markType = static_cast<sema::TypeID>(argRegs[0]), .kebabName = mk};
                const sema::MarkTarget ct = th.classSym->isFrame ? sema::MarkTarget::Frame
                                          : (th.classSym->isContract ? sema::MarkTarget::Contract
                                          : (th.classSym->isEnum ? sema::MarkTarget::Enum : sema::MarkTarget::Class));
                applyDynamicPendingMark(semaCtx, spec, diagSpan, ct, th.classSym, nullptr, nullptr, nullptr);
            }
            return true;
        case HostFuncId::ClassAddMarkStr:
            if (th.classSym) {
                const std::string mk = sema::pascalToKebab(StringFrame::loadFromSlots(argRegs).view());
                th.classSym->appliedMarks.push_back(mk);
                PendingMarkSpec spec{.kebabName = mk};
                const sema::MarkTarget ct = th.classSym->isFrame ? sema::MarkTarget::Frame
                                          : (th.classSym->isContract ? sema::MarkTarget::Contract
                                          : (th.classSym->isEnum ? sema::MarkTarget::Enum : sema::MarkTarget::Class));
                applyDynamicPendingMark(semaCtx, spec, diagSpan, ct, th.classSym, nullptr, nullptr, nullptr);
            }
            return true;
        case HostFuncId::ClassAddMarkObj:
            if (th.classSym) {
                PendingMarkSpec spec = extractPendingMarkFromObj(argRegs[0], semaCtx, procMod, heap);
                if (!spec.kebabName.empty()) {
                    th.classSym->appliedMarks.push_back(spec.kebabName);
                    const sema::MarkTarget ct = th.classSym->isFrame ? sema::MarkTarget::Frame
                                              : (th.classSym->isContract ? sema::MarkTarget::Contract
                                              : (th.classSym->isEnum ? sema::MarkTarget::Enum : sema::MarkTarget::Class));
                    applyDynamicPendingMark(semaCtx, spec, diagSpan, ct, th.classSym, nullptr, nullptr, nullptr);
                }
            }
            return true;
        case HostFuncId::ClassRemoveField: {
            if (th.classSym) {
                const std::string_view fn = StringFrame::loadFromSlots(argRegs).view();
                th.classSym->fields.erase(fn);
                th.classSym->fieldOrder.erase(
                    std::remove(th.classSym->fieldOrder.begin(), th.classSym->fieldOrder.end(), fn),
                    th.classSym->fieldOrder.end());
            }
            return true;
        }
        case HostFuncId::ClassRemoveMethodStr: {
            if (th.classSym) {
                const std::string_view mn = StringFrame::loadFromSlots(argRegs).view();
                for (size_t i = th.classSym->methods.size(); i-- > 0;) {
                    if (th.classSym->methods[i].name == mn) {
                        th.classSym->methods.erase(th.classSym->methods.begin() + static_cast<ptrdiff_t>(i));
                        for (auto& h : st.handles) {
                            if (h.classSym == th.classSym && h.methodIdx != kInvalidIdx) {
                                if (h.methodIdx == i) h.methodIdx = kInvalidIdx;
                                else if (h.methodIdx > i) --h.methodIdx;
                            }
                        }
                    }
                }
            }
            return true;
        }
        case HostFuncId::ClassRemoveMethodHandle: {
            if (TargetHandle* mTh = st.getHandle(argRegs[0]);
                th.classSym && mTh && mTh->classSym == th.classSym && mTh->methodIdx < th.classSym->methods.size()) {
                const size_t delIdx = mTh->methodIdx;
                th.classSym->methods.erase(th.classSym->methods.begin() + static_cast<ptrdiff_t>(delIdx));
                for (auto& h : st.handles) {
                    if (h.classSym == th.classSym && h.methodIdx != kInvalidIdx) {
                        if (h.methodIdx == delIdx) h.methodIdx = kInvalidIdx;
                        else if (h.methodIdx > delIdx) --h.methodIdx;
                    }
                }
            }
            return true;
        }
        case HostFuncId::ClassAddContract:
        case HostFuncId::ClassAddParent:
            if (th.classSym && argRegs[0] != 0) {
                const sema::TypeID bt = static_cast<sema::TypeID>(argRegs[0]);
                if (std::find(th.classSym->bases.begin(), th.classSym->bases.end(), bt) == th.classSym->bases.end()) {
                    th.classSym->bases.push_back(bt);
                }
            }
            return true;
        case HostFuncId::ClassMethodBuilder: {
            TargetHandle b;
            b.handleKind = HandleKind::MethodBuilder;
            b.methodBuilder = std::make_shared<MethodBuilderData>();
            b.methodBuilder->ownerCls = th.classSym;
            baseRegs[0] = st.allocHandle(std::move(b));
            return true;
        }
        case HostFuncId::ClassFieldBuilder: {
            TargetHandle b;
            b.handleKind = HandleKind::FieldBuilder;
            b.fieldBuilder = std::make_shared<FieldBuilderData>();
            b.fieldBuilder->ownerCls = th.classSym;
            baseRegs[0] = st.allocHandle(std::move(b));
            return true;
        }
        case HostFuncId::ClassConstructorBuilder: {
            TargetHandle b;
            b.handleKind = HandleKind::CtorBuilder;
            b.ctorBuilder = std::make_shared<CtorBuilderData>();
            b.ctorBuilder->ownerCls = th.classSym;
            baseRegs[0] = st.allocHandle(std::move(b));
            return true;
        }
        case HostFuncId::ClassDestructorBuilder: {
            TargetHandle b;
            b.handleKind = HandleKind::DtorBuilder;
            b.dtorBuilder = std::make_shared<DtorBuilderData>();
            b.dtorBuilder->ownerCls = th.classSym;
            baseRegs[0] = st.allocHandle(std::move(b));
            return true;
        }
        case HostFuncId::ClassRegister:
            baseRegs[0] = selfRaw;
            return true;

        case HostFuncId::FieldOwnerClassObj:
            baseRegs[0] = th.classSym ? static_cast<uint64_t>(th.classSym->typeId) : 0u;
            return true;
        case HostFuncId::FieldTypeObj:
            baseRegs[0] = fSym ? static_cast<uint64_t>(fSym->type) : 0u;
            return true;
        case HostFuncId::FieldTypeName:
            storeStr(fSym ? typeNameOf(fSym->type) : std::string_view{});
            return true;
        case HostFuncId::FieldAccess:
            baseRegs[0] = enumVal(procMod.accessEnumGlobalBase, fSym ? stringToAccessOrd(fSym->accessModifier) : 0u);
            return true;
        case HostFuncId::FieldMemoryColor: {
            uint8_t ord = 1;
            if (fSym) {
                ord = fSym->memoryColor ? memoryColorToOrd(*fSym->memoryColor)
                                        : (semaCtx && semaCtx->types.isValueType(fSym->type) ? 0u : 1u);
            }
            baseRegs[0] = enumVal(procMod.memoryColorEnumGlobalBase, ord);
            return true;
        }
        case HostFuncId::FieldIsLock:         storeBool(fSym && fSym->isLock); return true;
        case HostFuncId::FieldIsEmbody:       storeBool(fSym && fSym->isEmbody); return true;
        case HostFuncId::FieldIsClassManage:  storeBool(fSym && fSym->isClassManage); return true;
        case HostFuncId::FieldIsChain:        storeBool(fSym && fSym->isChain); return true;
        case HostFuncId::FieldHasInitializer: storeBool(fSym && fSym->decl && fSym->decl->initializer != nullptr); return true;
        case HostFuncId::FieldSetLock:        if (fSym) fSym->isLock = (argRegs[0] != 0); return true;
        case HostFuncId::FieldSetClassManage: if (fSym) fSym->isClassManage = (argRegs[0] != 0); return true;
        case HostFuncId::FieldSetAccess:      if (fSym) fSym->accessModifier = accessToString(readEnumOrd(argRegs[0], heap)); return true;
        case HostFuncId::FieldSetMemoryColor: if (fSym) fSym->memoryColor = ordToMemoryColor(readEnumOrd(argRegs[0], heap)); return true;
        case HostFuncId::FieldSetType:        if (fSym) fSym->type = static_cast<sema::TypeID>(argRegs[0]); return true;
        case HostFuncId::FieldSetInitializer: {
            if (fSym && semaCtx) {
                if (const frontend::Expr* ie = instantiateTemplateExpr(st, procMod, semaCtx, argRegs[0])) {
                    if (fSym->decl) {
                        const_cast<frontend::FieldDecl*>(fSym->decl)->initializer = cloneExpr(ie, nullptr, semaCtx, st);
                    } else {
                        auto fDecl = std::make_unique<frontend::FieldDecl>();
                        fDecl->name = fSym->name;
                        fDecl->initializer = cloneExpr(ie, nullptr, semaCtx, st);
                        fSym->decl = fDecl.get();
                        semaCtx->ownedFieldDecls.push_back(std::move(fDecl));
                    }
                }
            }
            return true;
        }
        case HostFuncId::FieldAddMarkClass:
            if (fSym) {
                const std::string mk = resolveMarkNameFromClass(argRegs[0]);
                fSym->appliedMarks.push_back(mk);
                PendingMarkSpec spec{.markType = static_cast<sema::TypeID>(argRegs[0]), .kebabName = mk};
                applyDynamicPendingMark(semaCtx, spec, diagSpan, sema::MarkTarget::Field, th.classSym, fSym, nullptr, nullptr);
            }
            return true;
        case HostFuncId::FieldAddMarkObj:
            if (fSym) {
                PendingMarkSpec spec = extractPendingMarkFromObj(argRegs[0], semaCtx, procMod, heap);
                if (!spec.kebabName.empty()) {
                    fSym->appliedMarks.push_back(spec.kebabName);
                    applyDynamicPendingMark(semaCtx, spec, diagSpan, sema::MarkTarget::Field, th.classSym, fSym, nullptr, nullptr);
                }
            }
            return true;
        case HostFuncId::FieldSelect:
        case HostFuncId::FieldSelectZero:
        case HostFuncId::FieldSet:
        case HostFuncId::FieldSetZero:
        case HostFuncId::FieldRegister:
            baseRegs[0] = (static_cast<HostFuncId>(hostId) == HostFuncId::FieldRegister) ? selfRaw : 0u;
            return true;

        case HostFuncId::MethodOwnerClassObj:
            baseRegs[0] = th.classSym ? static_cast<uint64_t>(th.classSym->typeId) : 0u;
            return true;
        case HostFuncId::MethodReturnTypeObj:
            baseRegs[0] = mSym ? static_cast<uint64_t>(mSym->returnType) : 0u;
            return true;
        case HostFuncId::MethodReturnTypeName:
            storeStr(mSym ? typeNameOf(mSym->returnType) : std::string_view{});
            return true;
        case HostFuncId::MethodAccess:
            baseRegs[0] = enumVal(procMod.accessEnumGlobalBase, mSym ? stringToAccessOrd(mSym->accessModifier) : 0u);
            return true;
        case HostFuncId::MethodUnifier:
            storeStr(mSym ? mSym->unifier : std::string_view{"0"});
            return true;
        case HostFuncId::MethodParamCount:
            storeInt(mSym ? static_cast<int64_t>(mSym->params.size()) : 0);
            return true;
        case HostFuncId::MethodGetParams: {
            std::vector<uint64_t> ids;
            if (mSym) {
                for (size_t i = 0; i < mSym->params.size(); ++i) {
                    ids.push_back(st.allocHandle(TargetHandle{
                        .kind = sema::MarkTarget::Param,
                        .classSym = th.classSym,
                        .methodIdx = th.methodIdx,
                        .paramIdx = i
                    }));
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::MethodIsLock:                 storeBool(mSym && mSym->isLock); return true;
        case HostFuncId::MethodIsEmbody:               storeBool(mSym && mSym->isEmbody); return true;
        case HostFuncId::MethodIsClassManage:          storeBool(mSym && mSym->isClassManage); return true;
        case HostFuncId::MethodIsNoGc:                 storeBool(mSym && mSym->isNoGc); return true;
        case HostFuncId::MethodIsAsync:                storeBool(mSym && mSym->decl && mSym->decl->isAsync); return true;
        case HostFuncId::MethodIsLazy:                 storeBool(mSym && mSym->isLazy); return true;
        case HostFuncId::MethodIsConstructor:          storeBool(mSym && mSym->decl && mSym->decl->isConstructor); return true;
        case HostFuncId::MethodIsDestructor:           storeBool(mSym && mSym->decl && mSym->decl->isDestructor); return true;
        case HostFuncId::MethodIsAsyncThreadApplicate: storeBool(mSym && mSym->isAsyncThreadApplicate); return true;
        case HostFuncId::MethodIsAutoProviding:        storeBool(mSym && mSym->isAutoProviding); return true;
        case HostFuncId::MethodSetNoGc:                if (mSym) mSym->isNoGc = (argRegs[0] != 0); return true;
        case HostFuncId::MethodSetLock:                if (mSym) mSym->isLock = (argRegs[0] != 0); return true;
        case HostFuncId::MethodSetClassManage:         if (mSym) mSym->isClassManage = (argRegs[0] != 0); return true;
        case HostFuncId::MethodSetAsyncThreadApplicate:if (mSym) mSym->isAsyncThreadApplicate = (argRegs[0] != 0); return true;
        case HostFuncId::MethodSetAutoProviding:       if (mSym) mSym->isAutoProviding = (argRegs[0] != 0); return true;
        case HostFuncId::MethodSetAccess:              if (mSym) mSym->accessModifier = accessToString(readEnumOrd(argRegs[0], heap)); return true;
        case HostFuncId::MethodSetUnifier:
            if (mSym && semaCtx) mSym->unifier = semaCtx->internString(std::string(StringFrame::loadFromSlots(argRegs).view()));
            return true;
        case HostFuncId::MethodSetReturnType:
            if (mSym) {
                mSym->returnType = static_cast<sema::TypeID>(argRegs[0]);
                mSym->inferReturnType = false;
            }
            return true;
        case HostFuncId::MethodAppendArgs: {
            if (mSym && semaCtx) {
                ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
                if (arr) {
                    const uint64_t* data = heap.arrayData(arr);
                    for (size_t i = 0; i < arr->length; ++i) {
                        if (TargetHandle* aTh = st.getHandle(data[i]); aTh && aTh->argData) {
                            mSym->params.push_back(makeParamSigFromArg(semaCtx, procMod, st, th.classSym, mSym->params, *aTh->argData));
                        }
                    }
                }
            }
            return true;
        }
        case HostFuncId::MethodAddArg: {
            if (mSym && semaCtx) {
                if (TargetHandle* aTh = st.getHandle(argRegs[0]); aTh && aTh->argData) {
                    mSym->params.push_back(makeParamSigFromArg(semaCtx, procMod, st, th.classSym, mSym->params, *aTh->argData));
                }
            }
            return true;
        }
        case HostFuncId::MethodAddRequire: {
            if (mSym && semaCtx) {
                if (const frontend::Expr* re = instantiateTemplateExpr(st, procMod, semaCtx, argRegs[0])) {
                    mSym->generatedRequires.push_back(re);
                }
            }
            return true;
        }
        case HostFuncId::MethodAddEnsure: {
            if (mSym && semaCtx) {
                if (const frontend::Expr* ee = instantiateTemplateExpr(st, procMod, semaCtx, argRegs[0])) {
                    mSym->generatedEnsures.push_back(ee);
                }
            }
            return true;
        }
        case HostFuncId::MethodAddDefer: {
            if (mSym && semaCtx) {
                const auto dk = static_cast<frontend::DeferKind>(readEnumOrd(argRegs[0], heap));
                if (const frontend::Stmt* ds = instantiateTemplateBlock(st, procMod, semaCtx, argRegs[1], diagSpan)) {
                    auto stPtr = frontend::makeStmt(diagSpan, frontend::DeferStmt{
                        .kind = dk,
                        .body = cloneStmt(ds, nullptr, semaCtx, st)
                    });
                    mSym->generatedDefers.push_back(&std::get<frontend::DeferStmt>(stPtr->node));
                    semaCtx->ownedStmts.push_back(std::move(stPtr));
                }
            }
            return true;
        }
        case HostFuncId::MethodPrependBody: {
            if (mSym && semaCtx) {
                if (const frontend::Stmt* bs = instantiateTemplateBlock(st, procMod, semaCtx, argRegs[0], diagSpan)) {
                    mSym->generatedPrepends.push_back(bs);
                }
            }
            return true;
        }
        case HostFuncId::MethodAppendBody: {
            if (mSym && semaCtx) {
                if (const frontend::Stmt* bs = instantiateTemplateBlock(st, procMod, semaCtx, argRegs[0], diagSpan)) {
                    mSym->generatedAppends.push_back(bs);
                }
            }
            return true;
        }
        case HostFuncId::MethodReplaceBody: {
            if (mSym && semaCtx) {
                if (const frontend::Stmt* bs = instantiateTemplateBlock(st, procMod, semaCtx, argRegs[0], diagSpan)) {
                    mSym->replaceOriginalBody = true;
                    mSym->generatedPrepends.clear();
                    mSym->generatedPrepends.push_back(bs);
                }
            }
            return true;
        }
        case HostFuncId::MethodRegister:
            baseRegs[0] = selfRaw;
            return true;

        case HostFuncId::ParamOwnerMethod: storeStr(mSym ? mSym->name : std::string_view{}); return true;
        case HostFuncId::ParamTypeObj:     baseRegs[0] = pSym ? static_cast<uint64_t>(pSym->type) : 0u; return true;
        case HostFuncId::ParamTypeName:    storeStr(pSym ? typeNameOf(pSym->type) : std::string_view{}); return true;
        case HostFuncId::ParamMemoryColor: baseRegs[0] = enumVal(procMod.memoryColorEnumGlobalBase, pSym ? paramModeToOrd(pSym->mode) : 1u); return true;
        case HostFuncId::ParamIsLock:      storeBool(pSym && pSym->isLock); return true;
        case HostFuncId::ParamIsLink:      storeBool(pSym && pSym->mode == sema::ParamMode::BorrowLink); return true;
        case HostFuncId::ParamIsProvided:  storeBool(pSym && pSym->isProvided); return true;
        case HostFuncId::ParamHasDefault:  storeBool(pSym && pSym->hasDefault); return true;
        case HostFuncId::ParamIsAsyncThreadApplicate: storeBool(pSym && pSym->isAsyncThreadApplicate); return true;
        case HostFuncId::ParamSetLock:     if (pSym) pSym->isLock = (argRegs[0] != 0); return true;
        case HostFuncId::ParamSetAsyncThreadApplicate: if (pSym) pSym->isAsyncThreadApplicate = (argRegs[0] != 0); return true;
        case HostFuncId::ParamSelect:
        case HostFuncId::ParamSelectZero:
        case HostFuncId::ParamSet:
        case HostFuncId::ParamSetZero:   baseRegs[0] = 0u; return true;

        case HostFuncId::VarTypeObj:         baseRegs[0] = th.localSym ? static_cast<uint64_t>(th.localSym->type) : 0u; return true;
        case HostFuncId::VarTypeName:        storeStr(th.localSym ? typeNameOf(th.localSym->type) : std::string_view{}); return true;
        case HostFuncId::VarIsLock:          storeBool(th.localSym && th.localSym->isLock); return true;
        case HostFuncId::VarIsCheckRequired: storeBool(th.localSym && th.localSym->isCheckRequired); return true;
        case HostFuncId::VarIsUsed:          storeBool(th.localSym && th.localSym->isUsed); return true;
        case HostFuncId::VarSetLock:         if (th.localSym) th.localSym->isLock = (argRegs[0] != 0); return true;
        case HostFuncId::VarSetCheckRequired:if (th.localSym) th.localSym->isCheckRequired = (argRegs[0] != 0); return true;

        case HostFuncId::StmtIsLoop:      storeBool(th.kind == sema::MarkTarget::Loop); return true;
        case HostFuncId::StmtIsFullSplit: storeBool(semaCtx && th.stmt && semaCtx->fullSplitStmts.contains(th.stmt)); return true;
        case HostFuncId::StmtSetFullSplit:
            if (semaCtx && th.stmt) {
                if (argRegs[0] != 0) semaCtx->fullSplitStmts.insert(th.stmt);
                else semaCtx->fullSplitStmts.erase(th.stmt);
            }
            return true;
        case HostFuncId::MethodIsAllowInfinite: storeBool(mSym && mSym->isAllowInfinite); return true;
        case HostFuncId::MethodSetAllowInfinite:
            if (mSym) mSym->isAllowInfinite = (argRegs[0] != 0);
            return true;
        case HostFuncId::StmtIsAllowInfinite: storeBool(semaCtx && th.stmt && semaCtx->allowInfiniteStmts.contains(th.stmt)); return true;
        case HostFuncId::StmtSetAllowInfinite:
            if (semaCtx && th.stmt) {
                if (argRegs[0] != 0) semaCtx->allowInfiniteStmts.insert(th.stmt);
                else semaCtx->allowInfiniteStmts.erase(th.stmt);
            }
            return true;

        default:
            outErr = "Unknown host function ID: " + std::to_string(hostId);
            return false;
    }
}

}

inline void attachNativeMarkProcessors(sema::TypeChecker& checker) {
    checker.setProcessorBinder([](const std::vector<const frontend::Program*>& programs,
                                  const sema::SemaContext& sema,
                                  sema::MarkRegistry& marks) {
        ir::Compiler compiler;
        ir::CompileResult compiled = compiler.compileProcessors(programs, sema);
        if (!compiled.ok()) {
            for (const auto& e : compiled.errors) {
                std::cerr << "[kinet] mark-processor compile error: " << e.message << '\n';
            }
            return;
        }

        auto mod = std::make_shared<ir::BytecodeModule>(std::move(compiled.module));
        std::string validErr;
        if (!VirtualMachine::validateModule(*mod, validErr)) {
            std::cerr << "[kinet] mark-processor bytecode validation error: " << validErr << '\n';
            return;
        }

        for (const frontend::Program* prog : programs) {
            if (!prog) continue;
            for (const auto& decl : prog->declarations) {
                const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
                if (!clsDecl || !clsDecl->isMarkProcessor) continue;
                const sema::ClassSymbol* sym = sema.findClassByDecl(clsDecl);
                if (!sym) continue;

                for (const auto& sig : sym->methods) {
                    if (sig.name == "compileFinish" && sig.params.size() == 1) {
                        const std::string funcName = std::string(clsDecl->name) + "::" + std::string(sig.name);
                        if (!mod->findFunction(funcName)) continue;

                        marks.addFinishProcessor([mod, funcName](sema::FinishProcessorContext& fctx) {
                            detail::ProcessorState st;
                            const uint64_t rootH = st.allocHandle(detail::TargetHandle{.kind = sema::MarkTarget::Project});
                            VirtualMachine execVm;

                            execVm.setHostHandler([&fctx, &st, &execVm, mod](uint16_t hostId, uint64_t* baseRegs, VmHeap& heap, std::string& outErr) -> bool {
                                return detail::handleCompileTargetHostCall(
                                    fctx.sema, *mod, st, execVm.globals(), 1, 0, core::Span{},
                                    fctx.reportError, fctx.reportWarning, hostId, baseRegs, heap, outErr);
                            });

                            VmConfig cfg;
                            cfg.skipValidation = true;
                            cfg.initRegs = [rootH](VmHeap&, const ir::BytecodeModule&, uint64_t* regs) {
                                regs[1] = rootH;
                            };
                            const VmResult res = execVm.execute(*mod, funcName, cfg);
                            if (!res.ok && fctx.reportError) {
                                fctx.reportError("mark-processor '" + funcName + "' failed: " + res.error, core::Span{});
                            }
                        });
                        continue;
                    }

                    if (sig.name != "compileExecute" || sig.params.empty()) continue;

                    const sema::TypeInfo& firstParam = sema.types.get(sig.params[0].type);
                    bool isBatch = false;
                    std::string markClassName;

                    if (firstParam.kind == sema::TypeKind::Mark) {
                        markClassName = firstParam.name;
                    } else if (firstParam.kind == sema::TypeKind::Array) {
                        const sema::TypeInfo& elemInfo = sema.types.get(firstParam.inner);
                        if (elemInfo.kind == sema::TypeKind::Mark) {
                            isBatch = true;
                            markClassName = elemInfo.name;
                        }
                    }

                    if (markClassName.empty()) continue;

                    std::string expectedTargetCls = "CompileTarget";
                    if (sig.params.size() >= 2) {
                        expectedTargetCls = sema.types.get(sig.params[1].type).name;
                    }

                    const std::string funcName = std::string(clsDecl->name) + "::" + std::string(sig.name);
                    if (!mod->findFunction(funcName)) continue;

                    auto callback = [mod, funcName, expectedTargetCls, markClassName, isBatch](sema::MarkProcessorContext& mctx) {
                        if (!detail::matchesExpectedTargetClass(expectedTargetCls, mctx.target)) {
                            return;
                        }

                        detail::ProcessorState st;
                        VirtualMachine execVm;
                        const size_t mIdx = detail::findMethodIndex(mctx.classSym, mctx.methodSym);
                        const size_t pIdx = detail::findParamIndex(mctx.methodSym, mctx.paramSym);
                        const uint64_t rootH = st.allocHandle(detail::TargetHandle{
                            .kind = mctx.target,
                            .classSym = mctx.classSym,
                            .fieldName = mctx.fieldSym ? mctx.fieldSym->name : std::string_view{},
                            .fieldSym = mctx.fieldSym,
                            .methodIdx = mIdx,
                            .paramIdx = pIdx,
                            .localSym = mctx.localSym,
                            .stmt = mctx.stmt
                        });

                        execVm.setHostHandler([&mctx, &st, &execVm, mod](uint16_t hostId, uint64_t* baseRegs, VmHeap& heap, std::string& outErr) -> bool {
                            return detail::handleCompileTargetHostCall(
                                mctx.sema, *mod, st, execVm.globals(), mctx.markCount, mctx.markIndex, mctx.mark.span,
                                mctx.reportError, mctx.reportWarning, hostId, baseRegs, heap, outErr);
                        });

                        VmConfig cfg;
                        cfg.skipValidation = true;
                        cfg.initRegs = [&mctx, markClassName, isBatch, rootH](VmHeap& heap, const ir::BytecodeModule& m, uint64_t* regs) {
                            if (!mctx.sema) return;
                            if (isBatch) {
                                ArrayHeader* arr = heap.allocArray(mctx.allMarks.size(), 1, false, HeapColor::Safe, true);
                                if (arr) {
                                    uint64_t* data = heap.arrayData(arr);
                                    for (size_t i = 0; i < mctx.allMarks.size(); ++i) {
                                        ObjectHeader* mo = detail::materializeMarkObject(*mctx.allMarks[i], markClassName, *mctx.sema, m, heap);
                                        data[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mo));
                                    }
                                    regs[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&arr->header));
                                }
                            } else {
                                ObjectHeader* mo = detail::materializeMarkObject(mctx.mark, markClassName, *mctx.sema, m, heap);
                                regs[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mo));
                            }
                            regs[2] = rootH;
                        };
                        const VmResult res = execVm.execute(*mod, funcName, cfg);
                        if (!res.ok && mctx.reportError) {
                            mctx.reportError("mark-processor '" + funcName + "' failed: " + res.error,
                                             mctx.mark.span);
                        }
                    };

                    if (isBatch) {
                        marks.setBatchProcessor(markClassName, std::move(callback));
                    } else {
                        marks.setProcessor(markClassName, std::move(callback));
                    }
                }
            }
        }
    });
}

}
