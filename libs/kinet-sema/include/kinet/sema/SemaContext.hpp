#pragma once

#include "kinet/core/PropsConfig.hpp"
#include "kinet/core/Span.h"
#include "kinet/frontend/Ast.hpp"
#include "kinet/sema/Marks.hpp"
#include "kinet/sema/Types.hpp"

#include <algorithm>
#include <deque>
#include <functional>
#include <memory>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kinet::sema {

struct MarkDefinition;

struct SemaDiagnostic {
    std::string message;
    core::Span span;
    bool isWarning = false;
    std::string contextLabel{};
    std::optional<core::Span> secondarySpan{};
    std::string secondaryLabel{};
};

enum class ParamMode : uint8_t {
    Value,
    Safe,
    BorrowLink,
    MoveScoped,
    Manual,
    Copy
};

struct ParamSig {
    std::string_view name;
    TypeID type = kErrorType;
    ParamMode mode = ParamMode::Safe;
    bool isLock = false;
    bool isAsyncThreadApplicate = false;
    bool isProvided = false;
    bool hasDefault = false;
    const frontend::Expr* defaultValueExpr = nullptr;
    std::vector<std::string> appliedMarks{};
    std::vector<const frontend::Mark*> appliedMarkAsts{};
    bool isGenericInstance = false;
    uint64_t genericOriginId = 0;
    std::vector<TypeID> genericArgTypes{};
    TypeID ownerTypeId = kErrorType;
};

struct MethodSig {
    uint64_t uniqueId = 0;
    const frontend::MethodDecl* decl = nullptr;
    std::string_view ownerClass;
    std::string_view name;
    std::string accessModifier = "public";
    std::string_view unifier = "0";
    bool isLock = false;
    bool isEmbody = false;
    bool isNoGc = false;
    bool isClassManage = false;
    bool isLazy = false;
    bool isAsync = false;
    bool isExtern = false;
    std::string externLib{};
    bool isAsyncThreadApplicate = false;
    bool isAutoProviding = false;
    bool isAllowInfinite = false;
    bool inferReturnType = false;
    bool replaceOriginalBody = false;
    uint32_t requiredPhaseMask = 0xFFFFFFFFu;
    uint32_t exitPhaseMask = 0;
    bool hasPhaseTransition = false;
    std::optional<std::string_view> overrideQualifier{};
    TypeID extensionTargetTypeId = kErrorType;
    std::vector<ParamSig> params;
    TypeID returnType = kNoneType;
    std::vector<std::string> appliedMarks{};
    std::vector<const frontend::Mark*> appliedMarkAsts{};
    std::vector<const frontend::Expr*> generatedRequires{};
    std::vector<const frontend::Expr*> generatedEnsures{};
    std::vector<const frontend::Stmt*> generatedPrepends{};
    std::vector<const frontend::Stmt*> generatedAppends{};
    std::vector<const frontend::DeferStmt*> generatedDefers{};
    std::vector<const frontend::ConstructStmt*> generatedConstructs{};
    bool isGenericInstance = false;
    uint64_t genericOriginId = 0;
    std::vector<TypeID> genericArgTypes{};
    TypeID ownerTypeId = kErrorType;
};

struct FieldSig {
    const frontend::FieldDecl* decl = nullptr;
    std::string_view name;
    TypeID type = kErrorType;
    std::string accessModifier = "public";
    std::optional<MemoryColor> memoryColor{};
    bool isLock = false;
    bool isEmbody = false;
    bool isClassManage = false;
    bool isChain = false;
    std::string_view chainTargetBase{};
    std::string_view chainTargetField{};
    uint16_t bitOffset = 0;
    uint8_t bitWidth = 0;
    bool isBitSigned = false;
    std::vector<std::string> appliedMarks{};
    std::vector<const frontend::Mark*> appliedMarkAsts{};
    bool isGenericInstance = false;
    uint64_t genericOriginId = 0;
    std::vector<TypeID> genericArgTypes{};
    TypeID ownerTypeId = kErrorType;
};

struct ClassSymbol {
    TypeID typeId = kErrorType;
    const frontend::ClassDecl* decl = nullptr;
    const frontend::Program* program = nullptr;
    std::string namespaceName{};
    std::string fqn{};
    std::string accessModifier = "public";
    std::optional<MemoryColor> classMemoryColor{};
    bool isFrame = false;
    bool isContract = false;
    bool isLambdaContract = false;
    bool isTemplate = false;
    bool isEnum = false;
    bool isMark = false;
    bool isRuntimeMark = false;
    bool isMarkProcessor = false;
    TypeID genericOrigin = kErrorType;
    std::vector<TypeID> genericArgTypes{};
    std::unordered_map<std::string, TypeID, TransparentStringHash, std::equal_to<>> genericTypeBindings{};
    bool isSealed = false;
    bool isLock = false;
    bool isAbstract = false;
    bool isNoGc = false;
    bool isCheckRequired = false;
    bool isPacked = false;
    uint32_t packedTotalBits = 0;
    uint32_t packedByteSize = 0;
    bool isSharedPhase = false;
    std::vector<std::string_view> phases{};
    uint32_t terminalPhaseMask = 0;
    std::vector<TypeID> bases{};
    std::unordered_map<std::string_view, std::vector<frontend::TypeRef>> genericParamBounds{};

    int findPhaseIndex(std::string_view pName) const noexcept {
        for (size_t i = 0; i < phases.size(); ++i) {
            if (phases[i] == pName) return static_cast<int>(i);
        }
        return -1;
    }
    std::unordered_map<std::string_view, FieldSig> fields{};
    std::vector<std::string_view> fieldOrder{};
    std::deque<MethodSig> methods{};
    std::vector<std::string> appliedMarks{};
    std::vector<const frontend::Mark*> appliedMarkAsts{};

    bool hasField(std::string_view name) const noexcept {
        return fields.contains(name);
    }

    bool hasMethod(std::string_view name) const noexcept {
        return std::any_of(methods.begin(), methods.end(),
                           [name](const MethodSig& m) { return m.name == name; });
    }

    void addGeneratedMethod(MethodSig sig) {
        methods.push_back(std::move(sig));
    }
};

struct LocalSymbol {
    std::string_view name;
    TypeID type = kErrorType;
    MemoryColor color = MemoryColor::Safe;
    bool isLock = false;
    bool isParam = false;
    bool isClassManage = false;
    bool isLazy = false;
    bool isMoved = false;
    bool isDeleted = false;
    bool isUsed = false;
    bool isCheckRequired = false;
    bool isChecked = false;
    bool hasExceptionTested = false;
    bool hasWarnedUnchecked = false;
    uint32_t arenaDepth = 0;
    uint32_t currentPhaseMask = 0;
    uint32_t slotIndex = 0;
    core::Span declSpan;
    std::vector<std::string> appliedMarks{};
    std::vector<const frontend::Mark*> appliedMarkAsts{};
    bool isGenericInstance = false;
    uint64_t genericOriginId = 0;
    std::vector<TypeID> genericArgTypes{};
    TypeID ownerTypeId = kErrorType;
    const frontend::VarDeclStmt* varDecl = nullptr;
};

struct ProvidedBinding {
    std::string_view paramName{};
    const frontend::Expr* provideExpr = nullptr;
    std::string_view localName{};
};

struct ExternFuncSig {
    std::string name{};
    std::string libPath{};
    TypeID returnType = kNoneType;
    std::vector<TypeID> paramTypes{};
};

struct ForInIteratorPlan {
    const MethodSig* iteratorMethod = nullptr;
    const MethodSig* hasNextMethod = nullptr;
    const MethodSig* nextMethod = nullptr;
    TypeID elemType = kErrorType;
    TypeID iterObjType = kErrorType;
};

struct SemaContext {
    core::ProjectProps props{};
    TypeRegistry types;
    std::unordered_map<std::string, ClassSymbol, TransparentStringHash, std::equal_to<>> classes;
    std::unordered_map<TypeID, std::string> typeIdToFqn;
    std::unordered_map<const frontend::ClassDecl*, std::string> declToFqn;

    std::unordered_map<const frontend::Expr*, TypeID> exprTypes;
    struct ResolvedVarInfo {
        TypeID type = kErrorType;
        MemoryColor color = MemoryColor::Safe;
        bool explicitType = false;
        bool isLock = false;
    };
    std::unordered_map<const frontend::VarDeclStmt*, ResolvedVarInfo> resolvedVars;
    std::unordered_map<const frontend::FieldDecl*, ResolvedVarInfo> resolvedFields;
    std::unordered_map<const frontend::ParamDecl*, ResolvedVarInfo> resolvedParams;
    std::unordered_set<const frontend::VarDeclStmt*> capturedBoxedVars;
    std::unordered_map<const frontend::Expr*, bool> implicitVarDecls;
    std::unordered_map<const frontend::Expr*, const MethodSig*> resolvedCalls;
    std::unordered_map<const frontend::Mark*, const MarkDefinition*> resolvedMarks;
    std::unordered_map<const frontend::TypeRef*, TypeID> resolvedTypePatterns;
    std::unordered_map<const frontend::ForInStmt*, ForInIteratorPlan> resolvedIterators;
    std::unordered_map<const frontend::EnumEntryDecl*, const MethodSig*> resolvedEnumEntries;
    std::unordered_map<const frontend::ConstructStmt*, const MethodSig*> resolvedConstructs;
    struct MethodRefTarget {
        TypeID targetContractType = kErrorType;
        const MethodSig* contractMethod = nullptr;
        const MethodSig* targetMethod = nullptr;
        TypeID ownerClassType = kErrorType;
        bool isImplicitThis = false;
        bool isStatic = false;
    };

    std::unordered_map<const frontend::LambdaExpr*, TypeID> lambdaTargets;
    std::unordered_map<const frontend::Expr*, MethodRefTarget> methodRefTargets;
    std::unordered_map<const frontend::MemberExpr*, TypeID> qualifiedBaseMember;
    std::unordered_map<const frontend::TupleUnpackStmt*, std::vector<TypeID>> tupleUnpackTypes;
    std::unordered_map<const frontend::Expr*, int64_t> constIntValues;
    std::unordered_map<const frontend::Expr*, std::vector<ProvidedBinding>> providedBindings;
    std::unordered_map<const frontend::BinaryExpr*, uint32_t> phaseTransitions;
    std::unordered_map<std::string, std::vector<const MethodSig*>> extensionMethods;
    std::unordered_set<const frontend::Expr*> arenaEscapeMoves;
    std::unordered_set<const frontend::Stmt*> fullSplitStmts;
    std::unordered_set<const frontend::Stmt*> allowInfiniteStmts;
    std::unordered_set<const void*> excludedDecls;
    std::unordered_map<const frontend::Expr*, TypeID> builtinTypeTargets;
    std::unordered_map<const frontend::Expr*, TypeID> builtinValueTargets;
    std::unordered_map<const frontend::Expr*, bool> varargCallSites;
    std::unordered_map<std::string, ExternFuncSig> externFuncs;
    std::unordered_map<const frontend::Expr*, const ExternFuncSig*> resolvedExternCalls;
    bool userUsesReflection = false;
    bool userUsesPlatform = false;
    std::deque<std::string> ownedStrings;
    std::vector<std::unique_ptr<frontend::ClassDecl>> ownedClassDecls;
    std::vector<std::unique_ptr<frontend::MethodDecl>> ownedMethodDecls;
    std::vector<std::unique_ptr<frontend::FieldDecl>> ownedFieldDecls;
    std::vector<std::unique_ptr<frontend::Stmt>> ownedStmts;
    std::vector<std::unique_ptr<frontend::Expr>> ownedExprs;
    std::vector<std::unique_ptr<frontend::Mark>> ownedMarks;
    std::vector<ClassSymbol*> generatedClasses;
    uint64_t nextMethodUid = 1;
    uint32_t dynamicMarkDepth = 0;
    std::function<void(const frontend::Mark&, MarkTarget, ClassSymbol*, FieldSig*, MethodSig*, ParamSig*)> applyDynamicMark;
    std::vector<SemaDiagnostic> diagnostics;

    std::string_view internString(std::string s) {
        ownedStrings.push_back(std::move(s));
        return ownedStrings.back();
    }

    const ClassSymbol* findClassByType(TypeID id) const noexcept {
        TypeID base = types.unwrapExact(id);
        while (base != kErrorType) {
            const TypeInfo& info = types.get(base);
            if (info.kind == TypeKind::NonNull || info.kind == TypeKind::Phased || info.kind == TypeKind::Exact) {
                base = info.inner;
            } else {
                break;
            }
        }
        if (auto it = typeIdToFqn.find(base); it != typeIdToFqn.end()) {
            if (auto cit = classes.find(it->second); cit != classes.end()) {
                return &cit->second;
            }
        }
        return nullptr;
    }

    ClassSymbol* findClassByDecl(const frontend::ClassDecl* decl) noexcept {
        if (auto it = declToFqn.find(decl); it != declToFqn.end()) {
            if (auto cit = classes.find(it->second); cit != classes.end()) {
                return &cit->second;
            }
        }
        return nullptr;
    }

    const ClassSymbol* findClassByDecl(const frontend::ClassDecl* decl) const noexcept {
        if (auto it = declToFqn.find(decl); it != declToFqn.end()) {
            if (auto cit = classes.find(it->second); cit != classes.end()) {
                return &cit->second;
            }
        }
        return nullptr;
    }

    bool hasErrors() const noexcept {
        return std::any_of(diagnostics.begin(), diagnostics.end(),
                           [](const SemaDiagnostic& d) { return !d.isWarning; });
    }
};

}