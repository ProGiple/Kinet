#pragma once

#include "kinet/frontend/Ast.hpp"
#include "kinet/frontend/Token.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::frontend {

struct ParseError {
    std::string message;
    core::Span span;
};

enum class Precedence : uint8_t {
    None         = 0,
    Assign       = 10,  // = += -= *= /= %= <<= >>= ?=
    Cascade      = 12,  // ..
    Ternary      = 15,  // cond ? a : b
    FlowCall     = 20,  // <-
    NullCoalesce = 25,  // ??
    Or           = 30,  // ||
    And          = 40,  // &&
    BitOr        = 50,  // |
    BitAnd       = 60,  // &
    Equality     = 70,  // == !=
    Comparison   = 80,  // < <= > >=
    Shift        = 90,  // << >>
    Term         = 100, // + -
    Factor       = 110, // * / %
    Power        = 120, // **
    Cast         = 125, // as
    Unary        = 130, // -x !x
    Postfix      = 140  // . ? [] ^ ++ --
};

class Parser {
public:
    explicit Parser(const std::vector<Token>& tokens, std::string_view source = {}) noexcept;

    Program parseProgram();
    ExprPtr parseExpression(Precedence minPrec = Precedence::None);

    const std::vector<ParseError>& errors() const noexcept { return errors_; }
    bool hasErrors() const noexcept { return !errors_.empty(); }

private:
    const Token& peek() const noexcept;
    const Token& peekAt(uint32_t offset) const noexcept;
    const Token& peekNext() const noexcept;
    const Token& previous() const noexcept;
    bool isAtEnd() const noexcept;
    bool check(TokenKind kind) const noexcept;
    const Token& advance() noexcept;
    bool match(TokenKind kind) noexcept;
    bool expect(TokenKind kind, std::string_view errorMsg);
    void synchronize() noexcept;
    bool isEnumEntryStart() const noexcept;
    EnumEntryDecl parseEnumEntryDecl(std::vector<Mark> marks);

    static Precedence infixPrecedence(TokenKind kind) noexcept;
    static bool isRightAssociative(TokenKind kind) noexcept;
    static core::Span mergeSpan(core::Span from, core::Span to) noexcept;
    static bool isAdjacent(const Token& a, const Token& b) noexcept;
    static bool isTypeStart(TokenKind kind) noexcept;
    static bool isBuiltinOpName(std::string_view name) noexcept;
    static bool endsWithBlockExpr(const Expr& expr) noexcept;

    void reportError(std::string message, core::Span span);

    TokenKind peekAfterHyphenatedWord() const noexcept;
    bool isParamStart() const noexcept;
    bool isNullSafeMemberAtCurrent() const noexcept;
    bool isLambdaAtParen() const noexcept;
    bool isTupleUnpackStart() const noexcept;

    void parseNamespace(Program& program);
    ImportDecl parseImport();
    std::vector<Mark> parseMarks();
    DeclPtr parseTopLevelDecl();
    DeclPtr parseClassDecl(std::vector<Mark> marks,
                           std::string_view access,
                           std::optional<TokenKind> memoryColor,
                           bool isLock,
                           bool isSealed,
                           core::Span startSpan);
    InheritanceDecl parseInheritanceDecl();
    FieldDecl parseFieldDecl(std::vector<Mark> marks,
                             std::string_view access,
                             std::optional<TokenKind> memoryColor,
                             bool isClassManage,
                             bool isLock,
                             bool isEmbody,
                             bool isChain);
    MethodDecl parseMethodDecl(std::vector<Mark> marks,
                               std::string_view access,
                               bool isClassManage,
                               bool isLock,
                               bool isOverride,
                               bool isEmbody,
                               bool isAsync,
                               bool isLazy,
                               std::vector<std::string_view> requiredPhases = {},
                               bool isExtern = false,
                               std::string externLib = {});
    ParamDecl parseParamDecl(std::vector<Mark> marks = {});
    TypeRef parseTypeRef(bool allowUnion = true);
    TypeRef parseSingleTypeRef();
    uint8_t parseConstBitWidth();

    static bool isWordToken(const Token& tok) noexcept;
    std::string_view parseHyphenatedWord(bool allowKeywords = false);
    StmtPtr parseBlock();
    StmtPtr parseStatement(std::vector<Mark> leadingMarks = {});
    StmtPtr parseVarDecl(bool expectSemicolon = true);
    StmtPtr parseIfStmt();
    StmtPtr parseWhileStmt();
    StmtPtr parseDoWhileStmt();
    StmtPtr parseForStmt(bool isReverse);
    StmtPtr parseTryStmt();
    StmtPtr parseDeleteStmt();
    StmtPtr parseReturnStmt();
    StmtPtr parseLoopControlStmt();
    StmtPtr parseEnsureStmt();
    StmtPtr parseDeferStmt();
    StmtPtr parseThatStmt();
    StmtPtr parseWhenStmt();
    StmtPtr parseConstructStmt();
    StmtPtr parseTupleUnpackStmt();
    StmtPtr parseArenaStmt();
    StmtPtr parseProvideStmt();
    std::vector<WhenBranch> parseWhenBranches();
    ExprPtr parseWhenExpr();
    ExprPtr parseLambdaExpr(core::Span openParenSpan);
    ExprPtr parseStringWithInterpolation(const Token& strTok);

    ExprPtr parsePrefix();
    ExprPtr parseInfix(ExprPtr left, Precedence prec);
    ExprPtr parseFlowCall(ExprPtr callee);
    ExprPtr parseCascade(ExprPtr target);
    ExprPtr parseIndex(ExprPtr object);
    ExprPtr parseMember(ExprPtr object, bool isNullSafe);
    ExprPtr parseArrayLiteral();
    ExprPtr parseBuiltinOp(const Token& nameTok);

    const std::vector<Token>& tokens_;
    std::string_view source_;
    uint32_t current_ = 0;
    bool pendingGreater_ = false;
    uint32_t recursionDepth_ = 0;
    static constexpr uint32_t kMaxRecursionDepth = 256;
    bool inMarkArg_ = false; // Не даёт `*next-mark` на новой строке слиться как умножение
    std::vector<ParseError> errors_;

    struct DepthGuard {
        uint32_t& d;
        bool ok;
        explicit DepthGuard(uint32_t& depth) noexcept : d(depth), ok(depth < kMaxRecursionDepth) { ++d; }
        ~DepthGuard() { --d; }
    };
};

} // namespace kinet::frontend