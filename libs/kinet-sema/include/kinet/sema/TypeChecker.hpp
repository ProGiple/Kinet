#pragma once

#include "kinet/core/Target.hpp"
#include "kinet/frontend/Ast.hpp"
#include "kinet/sema/Marks.hpp"
#include "kinet/sema/SemaContext.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kinet::sema {

class TypeChecker {
public:
    using ProcessorBinder = std::function<void(const std::vector<const frontend::Program*>&,
                                               const SemaContext&,
                                               MarkRegistry&)>;

    explicit TypeChecker(bool checkInfiniteLoops = true) noexcept
        : checkInfiniteLoops_(checkInfiniteLoops) {}

    void setTarget(core::TargetSpec target) noexcept {
        targetSpec_ = target;
        targetExplicitlySet_ = true;
    }
    const core::TargetSpec& target() const noexcept { return targetSpec_; }

    void setProcessorBinder(ProcessorBinder binder) noexcept { processorBinder_ = std::move(binder); }

    SemaContext analyze(const std::vector<const frontend::Program*>& programs);
    static core::ProjectProps parseProps(const std::vector<const frontend::Program*>& programs);
    SemaContext analyze(const frontend::Program& program);

    MarkRegistry& marks() noexcept { return marks_; }
    const MarkRegistry& marks() const noexcept { return marks_; }

private:
    struct NarrowingFact {
        std::string_view varName{};
        TypeID targetType = kErrorType;
    };

    struct ProgramImportScope {
        std::string namespaceName{};
        std::unordered_map<std::string, std::string, TransparentStringHash, std::equal_to<>> explicitTypes{};
        std::vector<std::string> wildcardNamespaces{};
        std::vector<std::string> recursiveWildcardNamespaces{};
        bool globalWildcard = false;
    };

    struct ActiveProvide {
        std::vector<std::string_view> path{};
        TypeID type = kErrorType;
        const frontend::Expr* expr = nullptr;
        core::Span span{};
    };

    static std::string joinPath(const std::vector<std::string_view>& parts);
    void buildImportScopes(const std::vector<const frontend::Program*>& programs);
    TypeID resolveNamedType(std::string_view name, core::Span span);

    void extractProjectProps(const std::vector<const frontend::Program*>& programs);
    void collectDeclarations(const std::vector<const frontend::Program*>& programs);
    void collectClassMembers(const frontend::ClassDecl& cls, ClassSymbol& sym, core::Span declSpan, bool runMarks);
    void resolveFrameAlgebra(const frontend::ClassDecl& cls, ClassSymbol& sym, core::Span declSpan);
    void validateFamilyTree(const ClassSymbol& sym, core::Span declSpan);
    bool satisfiesTemplate(TypeID candidate, const ClassSymbol& tmpl) const noexcept;
    std::optional<MemoryColor> effectiveClassColor(TypeID type) const noexcept;
    std::string suggestClosestIdent(std::string_view name) const;
    std::string suggestClosestType(std::string_view name) const;
    bool isCheckRequiredType(TypeID type) const noexcept;
    void markCheckedInExpr(const frontend::Expr& expr) noexcept;
    void markExceptionalHandled(const frontend::Expr& expr) noexcept;
    void warnIfUncheckedExceptional(const frontend::Expr& expr, core::Span span);
    void registerUserMark(const frontend::ClassDecl& cls, ClassSymbol& sym);
    const MarkDefinition* resolveMarkDefinition(std::string_view markName, core::Span span, bool reportIfMissing = true);
    bool isAllowedMarkFieldType(TypeID type) const noexcept;
    bool matchMarkArgs(const MarkDefinition& def,
                       const frontend::Mark& mark,
                       const std::vector<TypeID>& argTypes);
    void applyMarkRange(const frontend::Mark* marks,
                        size_t count,
                        MarkTarget target,
                        ClassSymbol* cls = nullptr,
                        FieldSig* field = nullptr,
                        MethodSig* method = nullptr,
                        ParamSig* param = nullptr,
                        LocalSymbol* local = nullptr,
                        const frontend::Stmt* stmt = nullptr);
    void applyMarks(const std::vector<frontend::Mark>& marks,
                    MarkTarget target,
                    ClassSymbol* cls = nullptr,
                    FieldSig* field = nullptr,
                    MethodSig* method = nullptr,
                    ParamSig* param = nullptr,
                    LocalSymbol* local = nullptr,
                    const frontend::Stmt* stmt = nullptr);
    TypeID resolveTypeRef(const frontend::TypeRef& ref);

    void checkClass(ClassSymbol& cls);
    void validateRuntimeExecute(const ClassSymbol& proc, const MethodSig& sig);
    void checkMethod(ClassSymbol& cls, MethodSig& sig);
    void checkStmt(const frontend::Stmt& stmt);
    void checkBlock(const frontend::BlockStmt& block);
    void checkVarDecl(const frontend::VarDeclStmt& decl,
                      const std::vector<frontend::Mark>& stmtMarks,
                      core::Span span);
    void checkIfStmt(const frontend::IfStmt& stmt);
    void checkWhileStmt(const frontend::Stmt& stmtNode, const frontend::WhileStmt& stmt, core::Span span);
    void checkDoWhileStmt(const frontend::Stmt& stmtNode, const frontend::DoWhileStmt& stmt, core::Span span);
    void checkForCStmt(const frontend::Stmt& stmtNode, const frontend::ForCStmt& stmt, core::Span span);
    void checkForInStmt(const frontend::Stmt& stmtNode, const frontend::ForInStmt& stmt);
    void checkTryStmt(const frontend::TryStmt& stmt);
    void checkDeleteStmt(const frontend::DeleteStmt& stmt, core::Span span);
    void checkLoopControlStmt(const frontend::LoopControlStmt& stmt, core::Span span);
    void checkReturnStmt(const frontend::ReturnStmt& stmt, core::Span span);
    void checkDeferStmt(const frontend::DeferStmt& stmt);
    void checkThatStmt(const frontend::ThatStmt& stmt, core::Span span);
    void checkConstructStmt(const frontend::ConstructStmt& stmt, core::Span span);
    void checkTupleUnpackStmt(const frontend::Stmt& stmtNode,
                              const frontend::TupleUnpackStmt& stmt,
                              const std::vector<frontend::Mark>& stmtMarks,
                              core::Span span);
    void checkArenaStmt(const frontend::ArenaStmt& stmt);
    void checkProvideStmt(const frontend::ProvideStmt& stmt);
    void finalizePackedFrame(ClassSymbol& sym, core::Span declSpan);
    int64_t computeTypeSizeBytes(TypeID tid) const noexcept;
    void scanMethodPhaseTransitions(const ClassSymbol& cls, MethodSig& sig);
    std::string formatPhaseMask(const ClassSymbol& cls, uint32_t mask) const;
    std::unordered_map<std::string_view, uint32_t> snapshotLocalPhases() const;
    void restoreLocalPhases(const std::unordered_map<std::string_view, uint32_t>& snap);
    void checkLoopPhaseInvariants(const std::unordered_map<std::string_view, uint32_t>& before, core::Span span);
    TypeID checkWhenCommon(const frontend::Expr& subject,
                           const std::vector<frontend::WhenBranch>& branches,
                           TypeID expectedType,
                           bool isExpr,
                           core::Span span);

    TypeID checkExpr(const frontend::Expr& expr, TypeID expectedType = kErrorType);
    void checkFieldInits(TypeID targetType, const std::vector<frontend::CallArg>& inits, core::Span span);
    TypeID checkLiteralExpr(const frontend::LiteralExpr& expr);
    TypeID checkIdentExpr(const frontend::Expr& exprNode, const frontend::IdentExpr& expr, TypeID expectedType);
    TypeID checkUnaryExpr(const frontend::Expr& exprNode, const frontend::UnaryExpr& expr, core::Span span);
    TypeID checkBinaryExpr(const frontend::Expr& exprNode, const frontend::BinaryExpr& expr, core::Span span);
    TypeID checkTernaryExpr(const frontend::TernaryExpr& expr, core::Span span, TypeID expectedType);
    TypeID checkMemberExpr(const frontend::Expr& exprNode, const frontend::MemberExpr& expr, TypeID expectedType);
    TypeID checkIndexExpr(const frontend::Expr& exprNode, const frontend::IndexExpr& expr, core::Span span);
    TypeID checkCallExpr(const frontend::CallExpr& expr, core::Span span, TypeID expectedType);
    TypeID checkNewExpr(const frontend::Expr& exprNode, const frontend::NewExpr& expr, TypeID expectedType = kErrorType);
    TypeID resolveNewType(const frontend::NewExpr& nw, TypeID expectedType, core::Span span);
    TypeID instantiateGenericClass(const ClassSymbol* baseSym,
                                   const std::vector<TypeID>& argTids,
                                   const std::vector<frontend::TypeRef>& argRefs,
                                   core::Span span);
    frontend::TypeRef typeIdToTypeRef(TypeID tid, core::Span span);
    TypeID checkUnifierExpr(const frontend::Expr& exprNode, const frontend::UnifierExpr& expr, TypeID expectedType);
    TypeID checkCastExpr(const frontend::CastExpr& expr, core::Span span, TypeID expectedType);
    TypeID checkArrayLiteralExpr(const frontend::ArrayLiteralExpr& expr, core::Span span, TypeID expectedType);
    TypeID checkTupleExpr(const frontend::TupleExpr& expr, core::Span span, TypeID expectedType);
    TypeID checkBuiltinOpExpr(const frontend::BuiltinOpExpr& expr, core::Span span);
    TypeID checkLoopExpr(const frontend::LoopExpr& expr, core::Span span, TypeID expectedType);
    TypeID checkCopyExpr(const frontend::CopyExpr& expr);
    TypeID checkWaitExpr(const frontend::WaitExpr& expr, core::Span span);
    TypeID checkLambdaExpr(const frontend::LambdaExpr& expr, core::Span span, TypeID expectedType);
    TypeID tryResolveMethodRef(const frontend::Expr& exprNode,
                               TypeID ownerType,
                               std::string_view methodName,
                               TypeID expectedType,
                               bool allowInstance,
                               bool allowStatic,
                               bool isImplicitThis);
    TypeID checkExceptionalWrapExpr(const frontend::ExceptionalWrapExpr& expr, core::Span span, TypeID expectedType);
    TypeID checkCascadeExpr(const frontend::Expr& exprNode, const frontend::CascadeExpr& expr, TypeID expectedType);

    struct ResolvedOverload {
        const MethodSig* method = nullptr;
        std::vector<int> argToParam{};
        bool packTrailingVararg = false;
    };

    const FieldSig* findFieldInHierarchy(TypeID receiverType, std::string_view name) const noexcept;
    bool checkMemberVisibility(TypeID ownerTypeId,
                               std::string_view ownerName,
                               const std::string& accessModifier,
                               std::string_view memberName,
                               core::Span span);
    std::vector<const MethodSig*> collectMethodCandidates(TypeID receiverType,
                                                          std::string_view name,
                                                          std::optional<std::string_view> unifier) const;
    std::optional<ResolvedOverload> matchOverloadArgs(const MethodSig& sig,
                                                      const std::vector<frontend::CallArg>& args,
                                                      const std::vector<TypeID>& argTypes,
                                                      TypeID receiverType = kErrorType);
    TypeID invokeMethodOnReceiver(const frontend::Expr* callSite,
                                  TypeID receiverType,
                                  std::string_view methodName,
                                  std::optional<std::string_view> unifier,
                                  const std::vector<frontend::CallArg>& args,
                                  const std::vector<TypeID>& argTypes,
                                  TypeID expectedType,
                                  core::Span span,
                                  const std::vector<frontend::TypeRef>* explicitGenericArgs = nullptr);
    bool inferMethodGenericArgs(const MethodSig& tmpl,
                                const std::vector<TypeID>& argTypes,
                                TypeID expectedType,
                                std::vector<TypeID>& outArgs) const;
    const MethodSig* instantiateGenericMethod(ClassSymbol& owner,
                                              const MethodSig& tmpl,
                                              const std::vector<TypeID>& typeArgs,
                                              core::Span span);
    frontend::TypeRef buildTypeRefFromTypeID(TypeID tid, core::Span span) const;
    std::optional<TypeID> checkConcurrencyMethod(TypeID objType,
                                                 std::string_view methodName,
                                                 const std::vector<frontend::CallArg>& args,
                                                 const std::vector<TypeID>& argTypes,
                                                 core::Span span);
    void markConcurrencyMoveIfNeeded(const frontend::Expr& argExpr, TypeID argType);

    void pushScope();
    void popScope();
    LocalSymbol* resolveLocal(std::string_view name) noexcept;
    TypeID getEffectiveLocalType(const LocalSymbol& sym) const noexcept;
    LocalSymbol* declareLocal(LocalSymbol sym);
    void applyNarrowingInCurrentScope(std::string_view varName, TypeID targetType);
    void invalidateBoolFactsFor(std::string_view varName);
    std::optional<NarrowingFact> extractPositiveNarrowing(const frontend::Expr& cond, bool& isNegated);
    void extractPositiveNarrowings(const frontend::Expr& cond, std::vector<NarrowingFact>& outFacts);

    bool isHandleType(TypeID type) const noexcept;
    bool isLockTarget(const frontend::Expr& expr) const noexcept;
    bool isSubtypeOf(TypeID sub, TypeID super) const noexcept;
    bool isAssignableWithHierarchy(TypeID target, TypeID source) const noexcept;
    bool containsSelfType(TypeID tid) const noexcept;
    TypeID substituteSelf(TypeID tid, TypeID selfType);
    bool typesMatchWithSelf(TypeID a, TypeID aSelf, TypeID b, TypeID bSelf) const noexcept;
    MemoryColor inferExprColor(const frontend::Expr& expr, TypeID type) const noexcept;
    bool checkColorCompatible(ParamMode expected, MemoryColor actual, TypeID argType, core::Span span);
    void validateAndTransferOwnership(MemoryColor targetColor,
                                      const frontend::Expr& rhs,
                                      TypeID rhsType,
                                      core::Span span);

    void checkObviousInfiniteLoop(const frontend::Expr& cond,
                                  const frontend::Stmt& body,
                                  const frontend::Stmt* init,
                                  const frontend::Expr* step,
                                  bool allowInfinite,
                                  core::Span span);
    void markTemplateLambdaCapturesUsed(const frontend::LambdaExpr& expr);

    const ClassSymbol* findClassByType(TypeID id) const noexcept;
    void reportError(std::string message, core::Span span,
                     std::optional<core::Span> secondarySpan = std::nullopt,
                     std::string secondaryLabel = {});
    void reportWarning(std::string message, core::Span span);

    bool matchesTargetMark(const std::vector<frontend::Mark>& marks) const;

    bool checkInfiniteLoops_ = true;
    core::TargetSpec targetSpec_ = core::TargetSpec::host();
    bool targetExplicitlySet_ = false;
    ProcessorBinder processorBinder_{};
    MarkRegistry marks_{};
    SemaContext ctx_{};
    std::vector<std::unordered_map<std::string_view, LocalSymbol>> scopes_{};
    std::vector<std::unordered_map<std::string_view, TypeID>> narrowedScopes_{};
    std::unordered_map<std::string_view, NarrowingFact> lockBoolFacts_{};

    std::unordered_map<const frontend::Program*, ProgramImportScope> importScopes_{};
    const frontend::Program* currentProgram_ = nullptr;
    ClassSymbol* currentClass_ = nullptr;
    MethodSig* currentMethod_ = nullptr;
    uint32_t loopDepth_ = 0;
    uint32_t tryDepth_ = 0;
    uint32_t arenaDepth_ = 0;
    bool inStaticLocalInit_ = false;
    uint32_t inCopyOperandDepth_ = 0;
    uint32_t forceMethodLookupDepth_ = 0;
    std::vector<size_t> lambdaScopeStack_{};
    uint32_t nextSlot_ = 0;
    std::vector<TypeID> whenResultStack_{};
    std::vector<TypeID> whenInferredStack_{};
    std::vector<std::vector<ActiveProvide>> provideScopes_{};
    std::vector<TypeID> inferredReturns_{};
    bool isInferringReturn_ = false;
    std::unordered_set<const MethodSig*> checkedMethods_{};
    std::vector<std::string_view> activeMethodGenericParams_{};
    uint64_t nextGenericMethodId_ = 1;
    bool inSignatureType_ = false;
};

}