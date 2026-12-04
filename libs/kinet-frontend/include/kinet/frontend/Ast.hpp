#pragma once

#include "kinet/core/Span.h"
#include "kinet/frontend/Token.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kinet::frontend {

struct Expr;
struct Stmt;
struct Decl;

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;
using DeclPtr = std::unique_ptr<Decl>;

// ==================== Types ====================

struct TypeRef {
    core::Span span{};
    std::string_view name{};
    std::vector<TypeRef> typeArgs{};
    bool isTuple = false;
    bool isUnion = false;                    // A || B
    bool isArray = false;
    bool isNullable = false;
    bool isNonNull = false;
    bool isExceptional = false;
    bool isExactType = false;                // lock Type (запрет полиморфизма)
    uint8_t bitWidth = 0;                    // bit[N] / sbit[N] (1..64)
    std::vector<std::string_view> phaseNames{}; // Obj@Opened or Obj@(Opened || Active)
    std::optional<TokenKind> memoryColor{};  // safe / manual / scoped на типе
};

// ==================== Expressions ====================

struct LiteralExpr {
    TokenKind kind = TokenKind::Eof;
    std::string_view value{};
};

struct IdentExpr {
    std::string_view name{};
};

struct GroupingExpr {
    ExprPtr inner{};
};

struct UnaryExpr {
    TokenKind op = TokenKind::Eof;
    ExprPtr operand{};
    bool isPostfix = false;
};

struct BinaryExpr {
    ExprPtr left{};
    TokenKind op = TokenKind::Eof;
    ExprPtr right{};
};

struct TernaryExpr {
    ExprPtr condition{};
    ExprPtr thenExpr{};
    ExprPtr elseExpr{};
};

struct MemberExpr {
    ExprPtr object{};
    std::string_view member{};
    bool isNullSafe = false;
};

struct IndexExpr {
    ExprPtr object{};
    ExprPtr index{};
};

struct CallArg {
    std::optional<std::string_view> name{}; // Именованный аргумент `timeout: 5000`
    ExprPtr value{};
    core::Span span{};
};

struct CallExpr {
    ExprPtr callee{};
    std::vector<CallArg> args{};
    bool isFlowCall = true;
};

struct NewExpr {
    TypeRef type{};
    std::optional<std::string_view> unifier{};
};

struct UnifierExpr {
    ExprPtr target{};
    std::string_view unifier{};
};

struct CastExpr {
    ExprPtr expr{};
    TypeRef targetType{};
    std::optional<std::string_view> binding{}; // x as Type alias
};

struct ArrayLiteralExpr {
    std::vector<ExprPtr> elements{};
};

struct BuiltinOpExpr {
    std::string_view opName{}; // classOf / wordOf / nameOf / sizeOf
    std::string_view target{};
    std::optional<TypeRef> targetType{};
};

struct FunExpr {
    ExprPtr target{};
};

struct LoopExpr {
    StmtPtr loop{};
};

struct RangeExpr {
    ExprPtr start{};
    ExprPtr end{};
    bool isExclusive = false;
};

struct WhenBranch {
    core::Span span{};
    bool isOther = false;
    std::vector<ExprPtr> patterns{};
    std::optional<TypeRef> typePattern{};
    std::optional<std::string_view> typeBinding{};
    std::optional<std::string_view> phasePattern{}; // as @Opened
    ExprPtr guard{};
    StmtPtr body{};
    ExprPtr exprBody{};
};

struct WhenExpr {
    ExprPtr subject{};
    std::vector<WhenBranch> branches{};
};

struct CopyExpr {
    ExprPtr operand{};
};

struct WaitExpr {
    ExprPtr operand{};
};

struct LambdaMethod {
    core::Span span{};
    std::optional<std::string_view> name{};
    std::vector<std::string_view> params{};
    StmtPtr body{};
    ExprPtr exprBody{};
};

struct LambdaExpr {
    std::vector<LambdaMethod> methods{};
};

struct ExceptionalWrapExpr {
    ExprPtr inner{};
};

struct CascadeExpr {
    ExprPtr target{};
    std::string_view member{};
    std::optional<TokenKind> assignOp{};
    ExprPtr assignRhs{};
    bool hasFlowArgs = false;
    std::vector<CallArg> args{};
};

using ExprNode = std::variant<
    LiteralExpr,
    IdentExpr,
    GroupingExpr,
    UnaryExpr,
    BinaryExpr,
    TernaryExpr,
    MemberExpr,
    IndexExpr,
    CallExpr,
    NewExpr,
    UnifierExpr,
    CastExpr,
    ArrayLiteralExpr,
    BuiltinOpExpr,
    FunExpr,
    LoopExpr,
    RangeExpr,
    WhenExpr,
    CopyExpr,
    WaitExpr,
    LambdaExpr,
    ExceptionalWrapExpr,
    CascadeExpr
>;

struct Expr {
    core::Span span{};
    ExprNode node;
};

// Метки используют CallArg (позиционные, именованные и T[]-варарги — как у методов)
struct Mark {
    core::Span span{};
    std::string_view name{};
    std::vector<CallArg> args{};
};

// ==================== Statements ====================

struct BlockStmt {
    std::vector<StmtPtr> statements{};
};

struct VarDeclStmt {
    std::string_view name{};
    std::optional<TypeRef> type{};
    ExprPtr initializer{};
    bool isLock = false;
    bool isLink = false;
    bool isCopy = false;
    bool isNonNullName = false;
    bool isClassManage = false;
    bool isLazy = false;
    std::optional<TokenKind> memoryColor{};
};

struct ExprStmt {
    ExprPtr expr{};
};

struct IfBranch {
    core::Span span{};
    ExprPtr condition{};
    StmtPtr body{};
};

struct IfStmt {
    std::vector<IfBranch> branches{};
    StmtPtr elseBranch{};
    StmtPtr afterBranch{};
};

struct WhileStmt {
    ExprPtr condition{};
    StmtPtr body{};
    StmtPtr elseBranch{};
    StmtPtr afterBranch{};
};

struct DoWhileStmt {
    StmtPtr body{};
    ExprPtr condition{};
    StmtPtr afterBranch{};
};

struct ForCStmt {
    StmtPtr init{};
    ExprPtr condition{};
    ExprPtr step{};
    StmtPtr body{};
    StmtPtr elseBranch{};
    StmtPtr afterBranch{};
};

struct ForInStmt {
    std::string_view varName{};
    ExprPtr startOrIterable{};
    ExprPtr rangeEnd{};
    ExprPtr step{};
    bool isExclusive = false;
    bool isReverse = false;
    StmtPtr body{};
    StmtPtr elseBranch{};
    StmtPtr afterBranch{};
};

struct TryStmt {
    std::optional<std::string_view> errorVar{};
    StmtPtr body{};
    std::vector<IfBranch> catches{};
    StmtPtr elseBranch{};
    StmtPtr afterBranch{};
};

struct DeleteStmt {
    ExprPtr target{};
};

struct ReturnStmt {
    std::vector<ExprPtr> values{};
};

struct LoopControlStmt {
    TokenKind kind = TokenKind::KwBreak;
    std::optional<std::string_view> loopIndex{};
};

struct EnsureStmt {
    ExprPtr condition{};
};

enum class DeferKind : uint8_t {
    Always,
    Return,
    Exception
};

struct DeferStmt {
    DeferKind kind = DeferKind::Always;
    StmtPtr body{};
};

struct ThatStmt {
    ExprPtr value{};
};

struct WhenStmt {
    ExprPtr subject{};
    std::vector<WhenBranch> branches{};
};

struct ConstructStmt {
    std::string_view baseName{};
    std::optional<std::string_view> unifier{};
    std::vector<CallArg> args{};
};

struct TupleUnpackTarget {
    std::string_view name{};
    std::optional<TypeRef> type{};
    core::Span span{};
};

struct TupleUnpackStmt {
    std::vector<TupleUnpackTarget> targets{};
    ExprPtr initializer{};
};

struct ArenaStmt {
    ExprPtr sizeExpr{};
    StmtPtr body{};
};

struct ProvideEntry {
    std::vector<std::string_view> path{};
    ExprPtr value{};
    core::Span span{};
};

struct ProvideStmt {
    std::vector<ProvideEntry> entries{};
    StmtPtr body{};
};

using StmtNode = std::variant<
    BlockStmt,
    VarDeclStmt,
    ExprStmt,
    IfStmt,
    WhileStmt,
    DoWhileStmt,
    ForCStmt,
    ForInStmt,
    TryStmt,
    DeleteStmt,
    ReturnStmt,
    LoopControlStmt,
    EnsureStmt,
    DeferStmt,
    ThatStmt,
    WhenStmt,
    ConstructStmt,
    TupleUnpackStmt,
    ArenaStmt,
    ProvideStmt
>;

struct Stmt {
    core::Span span{};
    std::vector<Mark> marks{};
    StmtNode node;
};

// ==================== Declarations ====================

struct GenericParam {
    core::Span span{};
    std::vector<Mark> marks{};
    std::string_view name{};
};

struct ParamDecl {
    core::Span span{};
    std::vector<Mark> marks{};
    std::string_view name{};
    TypeRef type{};
    ExprPtr defaultValue{};
    bool isLock = false;
    bool isLink = false;
    bool isCopy = false;
    bool isProvided = false;
    std::optional<TokenKind> memoryColor{};
};

struct InheritanceDecl {
    core::Span span{};
    TokenKind kind = TokenKind::KwExtend;
    std::string_view target{};
    std::string_view accessModifier{};
    std::vector<TypeRef> bases{};
};

struct FieldDecl {
    std::vector<Mark> marks{};
    std::string_view accessModifier{};
    bool isClassManage = false;
    bool isLock = false;
    bool isEmbody = false;
    bool isChain = false;
    std::optional<TokenKind> memoryColor{};
    std::string_view name{};
    std::optional<TypeRef> type{};
    ExprPtr initializer{};
};

struct MethodDecl {
    std::vector<Mark> marks{};
    std::string_view accessModifier{};
    bool isClassManage = false;
    bool isLock = false;
    bool isOverride = false;
    bool isEmbody = false;
    bool isAsync = false;
    bool isLazy = false;
    bool isProp = false;
    bool isExtern = false;
    bool isConstructor = false;
    bool isDestructor = false;
    std::string externLib{};

    std::vector<std::string_view> requiredPhases{}; // phase Opened || Active method
    std::optional<std::string_view> overrideQualifier{};
    std::string_view name{};
    std::optional<std::string_view> unifier{};
    std::vector<TypeRef> returnTypes{};

    std::vector<ParamDecl> params{};
    std::vector<InheritanceDecl> genericConstraints{};
    std::vector<ExprPtr> requireExprs{};

    StmtPtr body{};
};

    struct EnumEntryDecl {
        core::Span span{};
        std::vector<Mark> marks{};
        std::string_view name{};
        std::optional<std::string_view> ctorUnifier{};
        std::vector<CallArg> args{};
    };

    struct FrameAlgebraOp {
        bool isAdd = false; // true = '+', false = '-'
        std::string_view name{};
        core::Span span{};
    };

    struct ClassDecl {
        std::vector<Mark> marks{};
        std::string_view accessModifier{};
        std::optional<TokenKind> memoryColor{};
        bool isFrame = false;
        bool isContract = false;
        bool isLambdaContract = false;
        bool isTemplate = false;
        bool isEnum = false;
        bool isMark = false;
        bool isMarkProcessor = false;
        bool isProps = false;
        bool isSealed = false;
        bool isLock = false;
        bool isSharedPhase = false;
        std::vector<std::string_view> phases{};
        std::string_view name{};
        std::vector<GenericParam> genericParams{};
        std::optional<std::string_view> frameBase{};
        std::vector<FrameAlgebraOp> frameOps{};

        std::vector<InheritanceDecl> inheritances{};
        std::vector<EnumEntryDecl> enumEntries{};
        std::vector<FieldDecl> fields{};
        std::vector<MethodDecl> methods{};
    };

struct ImportDecl {
    std::vector<std::string_view> path{};
    std::optional<std::string_view> symbol{};
    bool isWildcard = false;
    bool isForeign = false;
    std::string foreignHeader{};
    std::string foreignLib{};
};

using DeclNode = std::variant<
    ClassDecl,
    FieldDecl,
    MethodDecl
>;

struct Decl {
    core::Span span{};
    DeclNode node;
};

struct Program {
    std::vector<std::string_view> namespacePath{};
    std::vector<ImportDecl> imports{};
    std::vector<DeclPtr> declarations{};
};

template <typename T>
ExprPtr makeExpr(core::Span span, T&& node) {
    return std::make_unique<Expr>(Expr{
        .span = span,
        .node = ExprNode(std::forward<T>(node))
    });
}

template <typename T>
StmtPtr makeStmt(core::Span span, T&& node) {
    return std::make_unique<Stmt>(Stmt{
        .span = span,
        .marks = {},
        .node = StmtNode(std::forward<T>(node))
    });
}

template <typename T>
DeclPtr makeDecl(core::Span span, T&& node) {
    return std::make_unique<Decl>(Decl{
        .span = span,
        .node = DeclNode(std::forward<T>(node))
    });
}

} // namespace kinet::frontend