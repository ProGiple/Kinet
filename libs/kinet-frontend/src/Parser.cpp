#include "kinet/frontend/Parser.hpp"
#include "kinet/frontend/Lexer.hpp"

#include <utility>

namespace kinet::frontend {

namespace {

constexpr Token kFallbackEof{
    .kind = TokenKind::Eof,
    .lexeme = {},
    .span = {}
};

bool isVarDeclModifier(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::KwLock:
        case TokenKind::KwLink:
        case TokenKind::KwCopy:
        case TokenKind::KwSafe:
        case TokenKind::KwManual:
        case TokenKind::KwScoped:
        case TokenKind::KwClassManage:
        case TokenKind::KwLazy:
            return true;
        default:
            return false;
    }
}

bool isMemoryColorToken(TokenKind kind) noexcept {
    return kind == TokenKind::KwSafe ||
           kind == TokenKind::KwManual ||
           kind == TokenKind::KwScoped;
}

bool isTypeDeclKeyword(TokenKind kind) noexcept {
    return kind == TokenKind::KwClass ||
           kind == TokenKind::KwFrame ||
           kind == TokenKind::KwContract ||
           kind == TokenKind::KwLambdaContract ||
           kind == TokenKind::KwTemplate ||
           kind == TokenKind::KwEnum ||
           kind == TokenKind::KwMark ||
           kind == TokenKind::KwMarkProcessor ||
           kind == TokenKind::KwProps;
}

}

Parser::Parser(const std::vector<Token>& tokens, std::string_view source) noexcept
    : tokens_(tokens), source_(source) {}

const Token& Parser::peek() const noexcept { return peekAt(0); }

const Token& Parser::peekAt(uint32_t offset) const noexcept {
    const uint32_t idx = current_ + offset;
    if (idx >= tokens_.size()) {
        return tokens_.empty() ? kFallbackEof : tokens_.back();
    }
    return tokens_[idx];
}

const Token& Parser::peekNext() const noexcept { return peekAt(1); }

const Token& Parser::previous() const noexcept {
    return (current_ == 0) ? peek() : tokens_[current_ - 1];
}

bool Parser::isAtEnd() const noexcept { return peek().kind == TokenKind::Eof; }

bool Parser::check(TokenKind kind) const noexcept {
    return !isAtEnd() && peek().kind == kind;
}

const Token& Parser::advance() noexcept {
    if (!isAtEnd()) {
        ++current_;
    }
    return previous();
}

bool Parser::match(TokenKind kind) noexcept {
    if (!check(kind)) {
        return false;
    }
    advance();
    return true;
}

bool Parser::expect(TokenKind kind, std::string_view errorMsg) {
    if (match(kind)) {
        return true;
    }
    reportError(std::string(errorMsg), peek().span);
    return false;
}

core::Span Parser::mergeSpan(core::Span from, core::Span to) noexcept {
    const uint32_t end = to.offset + to.length;
    const uint32_t length = (end >= from.offset) ? (end - from.offset) : from.length;
    return core::Span{
        .offset = from.offset,
        .length = length,
        .line = from.line,
        .column = from.column,
        .fileId = from.fileId
    };
}

bool Parser::isAdjacent(const Token& a, const Token& b) noexcept {
    return (a.span.offset + a.span.length) == b.span.offset;
}

bool Parser::isTypeStart(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::Identifier:
        case TokenKind::KwInt:
        case TokenKind::KwLong:
        case TokenKind::KwShort:
        case TokenKind::KwByte:
        case TokenKind::KwUint:
        case TokenKind::KwUlong:
        case TokenKind::KwUshort:
        case TokenKind::KwUbyte:
        case TokenKind::KwFloat:
        case TokenKind::KwDouble:
        case TokenKind::KwBool:
        case TokenKind::KwBit:
        case TokenKind::KwSbit:
        case TokenKind::KwNone:
        case TokenKind::KwAny:
        case TokenKind::LParen:
        case TokenKind::KwLock:
        case TokenKind::KwSafe:
        case TokenKind::KwManual:
        case TokenKind::KwScoped:
            return true;
        default:
            return false;
    }
}

bool Parser::isBuiltinOpName(std::string_view name) noexcept {
    return name == "classOf" || name == "wordOf" || name == "nameOf" || name == "sizeOf";
}

bool Parser::endsWithBlockExpr(const Expr& expr) noexcept {
    return std::holds_alternative<LoopExpr>(expr.node) ||
           std::holds_alternative<WhenExpr>(expr.node);
}

void Parser::reportError(std::string message, core::Span span) {
    errors_.push_back(ParseError{
        .message = std::move(message),
        .span = span
    });
}

TokenKind Parser::peekAfterHyphenatedWord() const noexcept {
    if (!check(TokenKind::Identifier)) {
        return peek().kind;
    }

    uint32_t offset = 1;
    while (peekAt(offset).kind == TokenKind::Minus &&
           peekAt(offset + 1).kind == TokenKind::Identifier &&
           isAdjacent(peekAt(offset - 1), peekAt(offset)) &&
           isAdjacent(peekAt(offset), peekAt(offset + 1))) {
        offset += 2;
    }
    return peekAt(offset).kind;
}

bool Parser::isParamStart() const noexcept {
    uint32_t offset = 0;
    while (true) {
        const TokenKind k = peekAt(offset).kind;
        if (k == TokenKind::KwLink || k == TokenKind::KwCopy ||
            k == TokenKind::KwProvided || k == TokenKind::KwLock ||
            isMemoryColorToken(k)) {
            ++offset;
            continue;
        }
        return k == TokenKind::KwArgument;
    }
}

bool Parser::isLambdaAtParen() const noexcept {
    uint32_t off = 0;
    if (peekAt(0).kind == TokenKind::Identifier &&
        peekAt(1).kind == TokenKind::Colon &&
        peekAt(2).kind == TokenKind::LBracket) {
        off = 2;
    } else if (peekAt(0).kind != TokenKind::LBracket) {
        return false;
    }
    ++off;
    while (peekAt(off).kind != TokenKind::Eof && peekAt(off).kind != TokenKind::RBracket) {
        if (peekAt(off).kind != TokenKind::Identifier && peekAt(off).kind != TokenKind::Comma) {
            return false;
        }
        ++off;
    }
    if (peekAt(off).kind != TokenKind::RBracket) return false;
    return peekAt(off + 1).kind == TokenKind::FatArrow;
}

bool Parser::isBareLambdaAtBracket() const noexcept {
    uint32_t off = 0;
    while (peekAt(off).kind != TokenKind::Eof && peekAt(off).kind != TokenKind::RBracket) {
        if (peekAt(off).kind != TokenKind::Identifier && peekAt(off).kind != TokenKind::Comma) {
            return false;
        }
        ++off;
    }
    if (peekAt(off).kind != TokenKind::RBracket) return false;
    return peekAt(off + 1).kind == TokenKind::FatArrow;
}

bool Parser::isTupleUnpackStart() const noexcept {
    if (!check(TokenKind::Identifier)) return false;
    uint32_t off = 0;
    size_t count = 0;
    while (true) {
        if (peekAt(off).kind != TokenKind::Identifier) return false;
        ++off;
        ++count;
        if (peekAt(off).kind == TokenKind::Colon) {
            ++off;
            int parenDepth = 0;
            while (peekAt(off).kind != TokenKind::Eof) {
                const TokenKind k = peekAt(off).kind;
                if (k == TokenKind::LParen) ++parenDepth;
                else if (k == TokenKind::RParen) {
                    if (parenDepth == 0) return false;
                    --parenDepth;
                } else if (parenDepth == 0 && (k == TokenKind::Comma || k == TokenKind::Assign)) {
                    break;
                } else if (k == TokenKind::Semicolon || k == TokenKind::LBrace || k == TokenKind::RBrace) {
                    return false;
                }
                ++off;
            }
        }
        if (peekAt(off).kind == TokenKind::Comma) {
            ++off;
            continue;
        }
        return count >= 2 && peekAt(off).kind == TokenKind::Assign;
    }
}

bool Parser::isNullSafeMemberAtCurrent() const noexcept {
    if (!check(TokenKind::Question)) {
        return false;
    }
    const Token& q = peek();
    const Token& next = peekNext();
    return next.kind == TokenKind::Identifier &&
           isAdjacent(q, next) &&
           peekAt(2).kind != TokenKind::Colon;
}

Program Parser::parseProgram() {
    Program program;

    if (check(TokenKind::KwNamespace)) {
        parseNamespace(program);
    }

    while (check(TokenKind::KwImport)) {
        program.imports.push_back(parseImport());
    }

    while (!isAtEnd()) {
        const uint32_t before = current_;
        if (DeclPtr decl = parseTopLevelDecl()) {
            program.declarations.push_back(std::move(decl));
        } else {
            synchronize();
            if (current_ == before && !isAtEnd()) {
                advance();
            }
        }
    }

    return program;
}

void Parser::parseNamespace(Program& program) {
    advance();
    if (!check(TokenKind::Semicolon)) {
        do {
            if (!expect(TokenKind::Identifier, "Expected namespace segment")) {
                synchronize();
                return;
            }
            program.namespacePath.push_back(previous().lexeme);
        } while (match(TokenKind::Dot));
    }
    expect(TokenKind::Semicolon, "Expected ';' after namespace declaration");
}

    std::vector<Mark> Parser::parseMarks() {
    std::vector<Mark> marks;
    while (match(TokenKind::Star)) {
        const core::Span startSpan = previous().span;
        const std::string_view firstSeg = parseHyphenatedWord(true);
        if (firstSeg.empty()) {
            reportError("Expected mark name after '*'", peek().span);
            break;
        }
        const char* nameStart = firstSeg.data();
        const char* nameEnd = firstSeg.data() + firstSeg.size();
        while (check(TokenKind::Dot) && isAdjacent(previous(), peek()) && isAdjacent(peek(), peekNext())) {
            advance(); // '.'
            const std::string_view seg = parseHyphenatedWord(true);
            if (seg.empty()) {
                reportError("Expected mark segment after '.'", peek().span);
                break;
            }
            nameEnd = seg.data() + seg.size();
        }
        const std::string_view name(nameStart, static_cast<size_t>(nameEnd - nameStart));

        Mark mark;
        mark.name = name;
        mark.span = mergeSpan(startSpan, previous().span);

        if (match(TokenKind::LeftArrow)) {
            const bool prevInMark = inMarkArg_;
            inMarkArg_ = true;
            bool seenNamed = false;
            do {
                const core::Span argStart = peek().span;
                std::optional<std::string_view> argName;
                if (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Colon) {
                    argName = advance().lexeme;
                    advance();
                    seenNamed = true;
                } else if (seenNamed) {
                    reportError("Positional argument cannot follow a named argument", peek().span);
                }

                ExprPtr arg = parseExpression(Precedence::FlowCall);
                if (!arg) break;

                const core::Span argSpan = mergeSpan(argStart, arg->span);
                mark.span = mergeSpan(startSpan, argSpan);
                mark.args.push_back(CallArg{
                    .name = argName,
                    .value = std::move(arg),
                    .span = argSpan
                });
            } while (match(TokenKind::Comma));
            inMarkArg_ = prevInMark;
        }

        marks.push_back(std::move(mark));
    }
    return marks;
}

    void Parser::synchronize() noexcept {
    if (!check(TokenKind::RBrace)) {
        advance();
    }

    while (!isAtEnd()) {
        if (previous().kind == TokenKind::Semicolon) {
            return;
        }

        switch (peek().kind) {
            case TokenKind::RBrace:
            case TokenKind::KwClass:
            case TokenKind::KwFrame:
            case TokenKind::KwContract:
            case TokenKind::KwEnum:
            case TokenKind::KwSealed:
            case TokenKind::KwField:
            case TokenKind::KwIf:
            case TokenKind::KwWhile:
            case TokenKind::KwDo:
            case TokenKind::KwFor:
            case TokenKind::KwForReverse:
            case TokenKind::KwTry:
            case TokenKind::KwWhen:
            case TokenKind::KwDefer:
            case TokenKind::KwDelete:
            case TokenKind::KwReturn:
                return;
            default:
                advance();
                break;
        }
    }
}

ImportDecl Parser::parseImport() {
    advance();
    ImportDecl decl;

    if (check(TokenKind::StringLiteral)) {
        std::string_view hdr = advance().lexeme;
        if (hdr.size() >= 2 && hdr.front() == '"' && hdr.back() == '"') hdr = hdr.substr(1, hdr.size() - 2);
        decl.isForeign = true;
        decl.foreignHeader = std::string(hdr);
        if (check(TokenKind::Identifier) && peek().lexeme == "from") {
            advance();
        } else {
            reportError("Expected 'from' after foreign header path", peek().span);
        }
        if (check(TokenKind::Identifier) && (peek().lexeme == "cpp" || peek().lexeme == "c")) {
            advance();
        } else {
            reportError("Expected 'cpp' or 'c' after 'from'", peek().span);
        }
        if (check(TokenKind::StringLiteral)) {
            std::string_view lib = advance().lexeme;
            if (lib.size() >= 2 && lib.front() == '"' && lib.back() == '"') lib = lib.substr(1, lib.size() - 2);
            decl.foreignLib = std::string(lib);
        }
        expect(TokenKind::Semicolon, "Expected ';' after import declaration");
        return decl;
    }

    if (match(TokenKind::Star)) {
        decl.isWildcard = true;
        if (match(TokenKind::Dot)) {
            if (expect(TokenKind::Star, "Expected '*' after '.*' in recursive import")) {
                decl.isRecursiveWildcard = true;
            }
        }
    } else {
        while (true) {
            if (match(TokenKind::Star)) {
                decl.isWildcard = true;
                if (match(TokenKind::Dot)) {
                    if (expect(TokenKind::Star, "Expected '*' after '.*' in recursive import")) {
                        decl.isRecursiveWildcard = true;
                    }
                }
                break;
            }
            if (!expect(TokenKind::Identifier, "Expected import path segment")) {
                synchronize();
                return decl;
            }
            decl.path.push_back(previous().lexeme);
            if (!match(TokenKind::Dot)) {
                break;
            }
        }

        if (!decl.isWildcard && match(TokenKind::HashBang)) {
            if (expect(TokenKind::Identifier, "Expected symbol name after '#!'")) {
                decl.symbol = previous().lexeme;
            }
        } else if (!decl.isWildcard && check(TokenKind::Hash)) {
            reportError("Expected '#!' before structure name in import declaration", peek().span);
            advance();
            if (check(TokenKind::Identifier) || check(TokenKind::Star)) advance();
        }
    }

    expect(TokenKind::Semicolon, "Expected ';' after import declaration");
    return decl;
}

DeclPtr Parser::parseTopLevelDecl() {
    const core::Span startSpan = peek().span;
    std::vector<Mark> marks = parseMarks();

    std::string_view access;
    std::optional<TokenKind> memoryColor;
    bool isLock = false;
    bool isSealed = false;

    while (!isAtEnd()) {
        if (match(TokenKind::KwLock))   { isLock = true; continue; }
        if (match(TokenKind::KwSealed)) { isSealed = true; continue; }
        if (isMemoryColorToken(peek().kind)) { memoryColor = advance().kind; continue; }
        if (check(TokenKind::Identifier) && access.empty()) {
            const TokenKind after = peekAfterHyphenatedWord();
            if (isTypeDeclKeyword(after) || after == TokenKind::KwLock ||
                after == TokenKind::KwSealed || isMemoryColorToken(after)) {
                access = parseHyphenatedWord();
                continue;
            }
        }
        break;
    }

    if (isTypeDeclKeyword(peek().kind)) {
        return parseClassDecl(std::move(marks), access, memoryColor, isLock, isSealed, startSpan);
    }

    reportError("Expected 'class', 'frame', 'contract', 'enum', 'mark', or 'mark-processor' declaration", peek().span);
    return nullptr;
}

bool Parser::isEnumEntryStart() const noexcept {
    if (!check(TokenKind::Identifier)) return false;
    const TokenKind next = peekNext().kind;
    if (next == TokenKind::Semicolon || next == TokenKind::LeftArrow) return true;
    if (next == TokenKind::Caret) {
        const TokenKind afterUni = peekAt(3).kind;
        return afterUni == TokenKind::Semicolon || afterUni == TokenKind::LeftArrow;
    }
    return false;
}

EnumEntryDecl Parser::parseEnumEntryDecl(std::vector<Mark> marks) {
    const core::Span startSpan = marks.empty() ? peek().span : marks.front().span;
    EnumEntryDecl entry;
    entry.marks = std::move(marks);

    if (expect(TokenKind::Identifier, "Expected enum entry name")) {
        entry.name = previous().lexeme;
    }

    if (match(TokenKind::Caret)) {
        if (match(TokenKind::IntLiteral) || match(TokenKind::StringLiteral)) {
            entry.ctorUnifier = previous().lexeme;
        } else {
            reportError("Expected integer or string constructor unifier after '^'", peek().span);
        }
    }

    if (match(TokenKind::LeftArrow)) {
        bool seenNamed = false;
        do {
            const core::Span argStart = peek().span;
            std::optional<std::string_view> argName;
            if (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Colon) {
                argName = advance().lexeme;
                advance();
                seenNamed = true;
            } else if (seenNamed) {
                reportError("Positional argument cannot follow a named argument", peek().span);
            }

            ExprPtr value = parseExpression(Precedence::FlowCall);
            if (!value) break;

            const core::Span argSpan = mergeSpan(argStart, value->span);
            entry.args.push_back(CallArg{
                .name = argName,
                .value = std::move(value),
                .span = argSpan
            });
        } while (match(TokenKind::Comma));
    }

    expect(TokenKind::Semicolon, "Expected ';' after enum entry");
    entry.span = mergeSpan(startSpan, previous().span);
    return entry;
}

DeclPtr Parser::parseClassDecl(std::vector<Mark> marks,
                               std::string_view access,
                               std::optional<TokenKind> memoryColor,
                               bool isLock,
                               bool isSealed,
                               core::Span startSpan) {
    ClassDecl cls;
    cls.marks = std::move(marks);
    cls.accessModifier = access;
    cls.memoryColor = memoryColor;
    cls.isLock = isLock;
    cls.isSealed = isSealed;

    const TokenKind kindTok = advance().kind;
    cls.isFrame = (kindTok == TokenKind::KwFrame);
    cls.isContract = (kindTok == TokenKind::KwContract || kindTok == TokenKind::KwLambdaContract);
    cls.isLambdaContract = (kindTok == TokenKind::KwLambdaContract);
    cls.isTemplate = (kindTok == TokenKind::KwTemplate);
    cls.isEnum = (kindTok == TokenKind::KwEnum);
    cls.isMark = (kindTok == TokenKind::KwMark);
    cls.isMarkProcessor = (kindTok == TokenKind::KwMarkProcessor);
    cls.isProps = (kindTok == TokenKind::KwProps);

    if (!expect(TokenKind::Identifier, "Expected type name")) {
        return nullptr;
    }
    cls.name = previous().lexeme;

    if (match(TokenKind::Less)) {
        do {
            const core::Span gpStart = peek().span;
            std::vector<Mark> gpMarks = parseMarks();
            if (!expect(TokenKind::Identifier, "Expected generic parameter name")) {
                return nullptr;
            }
            cls.genericParams.push_back(GenericParam{
                .span = mergeSpan(gpStart, previous().span),
                .marks = std::move(gpMarks),
                .name = previous().lexeme
            });
        } while (match(TokenKind::Comma));
        if (!expect(TokenKind::Greater, "Expected '>' after generic parameters")) {
            return nullptr;
        }
    }

    if (cls.isFrame && match(TokenKind::Assign)) {
        if (expect(TokenKind::Identifier, "Expected base frame name after '='")) {
            cls.frameBase = previous().lexeme;
            while (check(TokenKind::Plus) || check(TokenKind::Minus)) {
                const bool isAdd = (advance().kind == TokenKind::Plus);
                if (expect(TokenKind::Identifier, "Expected field or frame name in frame algebra")) {
                    cls.frameOps.push_back(FrameAlgebraOp{
                        .isAdd = isAdd,
                        .name = previous().lexeme,
                        .span = previous().span
                    });
                }
            }
        }
    }

    if (cls.isFrame && cls.frameBase && match(TokenKind::Semicolon)) {
        return makeDecl(startSpan, std::move(cls));
    }

    if (!expect(TokenKind::LBrace, "Expected '{' to start type body")) {
        return nullptr;
    }

    while (!check(TokenKind::RBrace) && !isAtEnd()) {
        const uint32_t before = current_;

        if (check(TokenKind::KwParent) || check(TokenKind::KwContract) || check(TokenKind::KwExtend)) {
            cls.inheritances.push_back(parseInheritanceDecl());
            continue;
        }

        if ((check(TokenKind::Identifier) && peek().lexeme == "shared" &&
             peekNext().kind == TokenKind::Identifier && peekNext().lexeme == "phase") ||
            (check(TokenKind::Identifier) && peek().lexeme == "phase" &&
             peekNext().kind == TokenKind::Identifier &&
             (peekAt(2).kind == TokenKind::Comma || peekAt(2).kind == TokenKind::Semicolon))) {
            if (peek().lexeme == "shared") {
                cls.isSharedPhase = true;
                advance();
            }
            advance();
            do {
                if (expect(TokenKind::Identifier, "Expected phase name")) {
                    cls.phases.push_back(previous().lexeme);
                }
            } while (match(TokenKind::Comma));
            expect(TokenKind::Semicolon, "Expected ';' after phase declaration");
            continue;
        }

        std::vector<Mark> memberMarks = parseMarks();

        if (cls.isEnum && isEnumEntryStart()) {
            cls.enumEntries.push_back(parseEnumEntryDecl(std::move(memberMarks)));
            continue;
        }

        if (cls.isProps && check(TokenKind::Identifier) && peek().lexeme == "prop") {
            advance();
            MethodDecl propM = parseMethodDecl(
                std::move(memberMarks), {},
                false, false, false, false, false, false, {});
            propM.isProp = true;
            cls.methods.push_back(std::move(propM));
            continue;
        }

        std::string_view memberAccess;
        std::optional<TokenKind> memberColor;
        bool isClassManage = false;
        bool isMemberLock = false;
        bool isOverride = false;
        bool isEmbody = false;
        bool isAsync = false;
        bool isLazy = false;
        bool isChain = false;
        bool isExtern = false;
        std::string externLib;
        std::string_view externLibIdent;
        std::vector<std::string_view> requiredPhases;

        while (!isAtEnd()) {
            if (match(TokenKind::KwClassManage)) { isClassManage = true; continue; }
            if (match(TokenKind::KwLock))        { isMemberLock = true; continue; }
            if (match(TokenKind::KwOverride))    { isOverride = true; continue; }
            if (match(TokenKind::KwEmbody))      { isEmbody = true; continue; }
            if (match(TokenKind::KwAsync))       { isAsync = true; continue; }
            if (match(TokenKind::KwLazy))        { isLazy = true; continue; }
            if (match(TokenKind::KwChain))       { isChain = true; continue; }
            if (isMemoryColorToken(peek().kind)) { memberColor = advance().kind; continue; }

            if (check(TokenKind::Identifier) && peek().lexeme == "extern" &&
                peekNext().kind == TokenKind::StringLiteral) {
                advance();
                advance();
                isExtern = true;
                if (check(TokenKind::StringLiteral)) {
                    std::string_view raw = advance().lexeme;
                    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') raw = raw.substr(1, raw.size() - 2);
                    externLib = std::string(raw);
                } else if (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Identifier) {
                    externLibIdent = advance().lexeme;
                }
                continue;
            }

            if (check(TokenKind::Identifier) && peek().lexeme == "phase" &&
                peekNext().kind == TokenKind::Identifier &&
                peekAt(2).kind != TokenKind::Comma && peekAt(2).kind != TokenKind::Semicolon &&
                peekAt(2).kind != TokenKind::LBrace && peekAt(2).kind != TokenKind::LParen) {
                advance();
                do {
                    if (expect(TokenKind::Identifier, "Expected phase name")) {
                        requiredPhases.push_back(previous().lexeme);
                    }
                } while (match(TokenKind::OrOr));
                continue;
            }

            if (check(TokenKind::Identifier) && memberAccess.empty()) {
                const TokenKind after = peekAfterHyphenatedWord();
                if (after != TokenKind::LBrace && after != TokenKind::LParen &&
                    after != TokenKind::Caret && after != TokenKind::Semicolon &&
                    after != TokenKind::Dot && after != TokenKind::Colon &&
                    after != TokenKind::Less) {
                    memberAccess = parseHyphenatedWord();
                    continue;
                }
            }
            break;
        }

        if (match(TokenKind::KwField)) {
            cls.fields.push_back(parseFieldDecl(
                std::move(memberMarks), memberAccess, memberColor, isClassManage, isMemberLock, isEmbody, isChain));
        } else if (check(TokenKind::Identifier) || check(TokenKind::KwConstructor) ||
                   check(TokenKind::KwDestructor) || check(TokenKind::KwBit) || check(TokenKind::KwSbit) ||
                   check(TokenKind::KwOperator) || peekNext().kind == TokenKind::Colon) {
            MethodDecl md = parseMethodDecl(
                std::move(memberMarks), memberAccess,
                isClassManage, isMemberLock, isOverride, isEmbody,
                isAsync, isLazy, std::move(requiredPhases), isExtern, std::move(externLib));
            md.externLibIdent = externLibIdent;
            cls.methods.push_back(std::move(md));
        } else {
            reportError("Unexpected token in class body", peek().span);
            synchronize();
            if (current_ == before && !isAtEnd()) {
                advance();
            }
        }
    }

    expect(TokenKind::RBrace, "Expected '}' after class body");
    return makeDecl(mergeSpan(startSpan, previous().span), std::move(cls));
}

InheritanceDecl Parser::parseInheritanceDecl() {
    const Token& kw = advance();
    InheritanceDecl decl;
    decl.kind = kw.kind;
    decl.span = kw.span;

    if (match(TokenKind::KwThis) || match(TokenKind::Identifier)) {
        decl.target = previous().lexeme;
    } else {
        reportError("Expected target type or 'this' in inheritance declaration", peek().span);
    }

    decl.accessModifier = parseHyphenatedWord(false);
    if (decl.accessModifier.empty()) {
        reportError("Expected access modifier in inheritance declaration", peek().span);
    }

    do {
        decl.bases.push_back(parseTypeRef());
    } while (match(TokenKind::Comma));

    expect(TokenKind::Semicolon, "Expected ';' after inheritance declaration");
    decl.span = mergeSpan(kw.span, previous().span);
    return decl;
}

FieldDecl Parser::parseFieldDecl(std::vector<Mark> marks,
                                 std::string_view access,
                                 std::optional<TokenKind> memoryColor,
                                 bool isClassManage,
                                 bool isLock,
                                 bool isEmbody,
                                 bool isChain) {
    FieldDecl field;
    field.marks = std::move(marks);
    field.accessModifier = access;
    field.memoryColor = memoryColor;
    field.isClassManage = isClassManage;
    field.isLock = isLock;
    field.isEmbody = isEmbody;
    field.isChain = isChain;

    if (expect(TokenKind::Identifier, "Expected field name")) {
        field.name = previous().lexeme;
    }
    if (match(TokenKind::Colon)) {
        field.type = parseTypeRef();
    }
    if (match(TokenKind::Assign)) {
        field.initializer = parseExpression(Precedence::None);
    }

    expect(TokenKind::Semicolon, "Expected ';' after field declaration");
    return field;
}

MethodDecl Parser::parseMethodDecl(std::vector<Mark> marks,
                                   std::string_view access,
                                   bool isClassManage,
                                   bool isLock,
                                   bool isOverride,
                                   bool isEmbody,
                                   bool isAsync,
                                   bool isLazy,
                                   std::vector<std::string_view> requiredPhases,
                                   bool isExtern,
                                   std::string externLib) {
    MethodDecl method;
    method.marks = std::move(marks);
    method.accessModifier = access;
    method.isClassManage = isClassManage;
    method.isLock = isLock;
    method.isOverride = isOverride;
    method.isEmbody = isEmbody;
    method.isAsync = isAsync;
    method.isLazy = isLazy;
    method.isExtern = isExtern;
    method.externLib = std::move(externLib);
    method.requiredPhases = std::move(requiredPhases);

    if (match(TokenKind::KwConstructor)) {
        method.isConstructor = true;
        method.name = "constructor";
    } else if (match(TokenKind::KwDestructor)) {
        method.isDestructor = true;
        method.name = "destructor";
    } else if (match(TokenKind::KwOperator)) {
        if (match(TokenKind::Plus))           method.name = "$op_add";
        else if (match(TokenKind::Minus))     method.name = "$op_sub";
        else if (match(TokenKind::Star))      method.name = "$op_mul";
        else if (match(TokenKind::Slash))     method.name = "$op_div";
        else if (match(TokenKind::Percent))   method.name = "$op_mod";
        else if (match(TokenKind::Power))     method.name = "$op_pow";
        else if (match(TokenKind::EqEq))      method.name = "$op_eq";
        else if (match(TokenKind::BangEq))    method.name = "$op_ne";
        else if (match(TokenKind::Less))      method.name = "$op_lt";
        else if (match(TokenKind::LessEq))    method.name = "$op_le";
        else if (match(TokenKind::Greater))   method.name = "$op_gt";
        else if (match(TokenKind::GreaterEq)) method.name = "$op_ge";
        else if (match(TokenKind::Amp))       method.name = "$op_bitand";
        else if (match(TokenKind::Pipe))      method.name = "$op_bitor";
        else if (match(TokenKind::Shl))       method.name = "$op_shl";
        else if (match(TokenKind::Shr))       method.name = "$op_shr";
        else if (match(TokenKind::Bang))      method.name = "$op_not";
        else if (match(TokenKind::LBracket)) {
            expect(TokenKind::RBracket, "Expected ']' after 'operator['");
            if (match(TokenKind::Assign)) {
                method.name = "$op_index_set";
            } else {
                method.name = "$op_index";
            }
        } else if (match(TokenKind::Identifier) && previous().lexeme == "CAST") {
            method.name = "$op_cast";
        } else {
            reportError("Unsupported operator in 'operator' declaration", peek().span);
        }
    } else {
        if (isOverride && check(TokenKind::Identifier) && peekNext().kind == TokenKind::Dot) {
            method.overrideQualifier = advance().lexeme;
            advance();
        }
        if (!isAtEnd() && peekNext().kind == TokenKind::Colon) {
            const Token targetTok = advance();
            advance();
            TypeRef extT;
            extT.name = targetTok.lexeme;
            extT.span = targetTok.span;
            method.extensionTargetType = std::move(extT);
            if (expect(TokenKind::Identifier, "Expected extension method name after ':'")) {
                method.name = previous().lexeme;
            }
        } else if (match(TokenKind::KwBit) || match(TokenKind::KwSbit) || expect(TokenKind::Identifier, "Expected method name")) {
            method.name = previous().lexeme;
        }
    }

    if (match(TokenKind::Less)) {
        do {
            const core::Span gpStart = peek().span;
            std::vector<Mark> gpMarks = parseMarks();
            if (!expect(TokenKind::Identifier, "Expected generic parameter name")) {
                return method;
            }
            method.genericParams.push_back(GenericParam{
                .span = mergeSpan(gpStart, previous().span),
                .marks = std::move(gpMarks),
                .name = previous().lexeme
            });
        } while (match(TokenKind::Comma));
        if (!expect(TokenKind::Greater, "Expected '>' after generic parameters")) {
            return method;
        }
    }

    if (match(TokenKind::Caret)) {
        if (match(TokenKind::IntLiteral) || match(TokenKind::StringLiteral)) {
            method.unifier = previous().lexeme;
        } else {
            reportError("Expected integer or string unifier after '^'", peek().span);
        }
    }

    if (match(TokenKind::LParen)) {
        if (!check(TokenKind::RParen)) {
            do {
                method.returnTypes.push_back(parseTypeRef());
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "Expected ')' after method return types");
    }

    if ((isEmbody || isExtern) && match(TokenKind::Semicolon)) {
        return method;
    }

    if (match(TokenKind::FatArrow)) {
        const core::Span bodyStart = previous().span;
        ExprPtr exprBody = parseExpression(Precedence::None);
        expect(TokenKind::Semicolon, "Expected ';' after '=>' method body");
        if (exprBody) {
            BlockStmt block;
            const core::Span sSpan = exprBody->span;
            if (!method.returnTypes.empty()) {
                ReturnStmt rs;
                rs.values.push_back(std::move(exprBody));
                block.statements.push_back(makeStmt(sSpan, std::move(rs)));
            } else {
                block.statements.push_back(makeStmt(sSpan, ExprStmt{.expr = std::move(exprBody)}));
            }
            method.body = makeStmt(mergeSpan(bodyStart, previous().span), std::move(block));
        }
        return method;
    }

    if (!expect(TokenKind::LBrace, "Expected '{' to start method body")) {
        return method;
    }

    const core::Span bodyStart = previous().span;
    BlockStmt block;
    uint8_t stage = 0;

    while (!check(TokenKind::RBrace) && !isAtEnd()) {
        const uint32_t before = current_;
        std::vector<Mark> pendingMarks = parseMarks();

        if (isParamStart()) {
            if (stage > 0) {
                reportError("Method arguments must be declared before inheritance, 'require', and body statements", peek().span);
            }
            method.params.push_back(parseParamDecl(std::move(pendingMarks)));
            continue;
        }

        if (check(TokenKind::KwParent) || check(TokenKind::KwContract) || check(TokenKind::KwExtend)) {
            if (!pendingMarks.empty()) {
                reportError("Marks cannot be attached to inheritance constraints", pendingMarks.front().span);
            }
            if (stage > 1) {
                reportError("Generic constraints must appear before 'require' and body statements", peek().span);
            } else {
                stage = 1;
            }
            method.genericConstraints.push_back(parseInheritanceDecl());
            continue;
        }

        if (match(TokenKind::KwRequire)) {
            if (!pendingMarks.empty()) {
                reportError("Marks cannot be attached to 'require' clauses", pendingMarks.front().span);
            }
            if (stage > 2) {
                reportError("'require' checks must appear before method body statements", previous().span);
            } else {
                stage = 2;
            }
            if (ExprPtr cond = parseExpression(Precedence::None)) {
                method.requireExprs.push_back(std::move(cond));
            }
            expect(TokenKind::Semicolon, "Expected ';' after 'require' condition");
            continue;
        }

        stage = 3;
        if (StmtPtr stmt = parseStatement(std::move(pendingMarks))) {
            block.statements.push_back(std::move(stmt));
        } else {
            synchronize();
            if (current_ == before && !isAtEnd()) {
                advance();
            }
        }
    }

    expect(TokenKind::RBrace, "Expected '}' after method body");
    method.body = makeStmt(mergeSpan(bodyStart, previous().span), std::move(block));
    return method;
}

    ParamDecl Parser::parseParamDecl(std::vector<Mark> marks) {
    const core::Span startSpan = marks.empty() ? peek().span : marks.front().span;
    ParamDecl param;
    param.marks = std::move(marks);

    while (true) {
        if (match(TokenKind::KwLock))     { param.isLock = true; continue; }
        if (match(TokenKind::KwLink))     { param.isLink = true; continue; }
        if (match(TokenKind::KwCopy))     { param.isCopy = true; continue; }
        if (match(TokenKind::KwProvided)) { param.isProvided = true; continue; }
        if (isMemoryColorToken(peek().kind)) {
            param.memoryColor = advance().kind;
            continue;
        }
        break;
    }

    expect(TokenKind::KwArgument, "Expected 'argument' or '-arg'");

    if (expect(TokenKind::Identifier, "Expected parameter name")) {
        param.name = previous().lexeme;
    }
    if (expect(TokenKind::Colon, "Expected ':' before parameter type")) {
        param.type = parseTypeRef();
    }
    if (match(TokenKind::Assign)) {
        param.defaultValue = parseExpression(Precedence::None);
    }

    expect(TokenKind::Semicolon, "Expected ';' after parameter declaration");
    param.span = mergeSpan(startSpan, previous().span);
    return param;
}

uint8_t Parser::parseConstBitWidth() {
    ExprPtr expr = parseExpression(Precedence::None);
    if (!expr) return 0;
    auto evalConst = [](auto&& self, const Expr& e, bool& ok) -> int64_t {
        if (const auto* lit = std::get_if<LiteralExpr>(&e.node); lit && lit->kind == TokenKind::IntLiteral) {
            int64_t val = 0;
            for (char c : lit->value) {
                if (c == '_') continue;
                if (c < '0' || c > '9') break;
                val = val * 10 + (c - '0');
            }
            return val;
        }
        if (const auto* grp = std::get_if<GroupingExpr>(&e.node)) return self(self, *grp->inner, ok);
        if (const auto* bin = std::get_if<BinaryExpr>(&e.node)) {
            const int64_t l = self(self, *bin->left, ok);
            const int64_t r = self(self, *bin->right, ok);
            if (!ok) return 0;
            switch (bin->op) {
                case TokenKind::Plus:  return l + r;
                case TokenKind::Minus: return l - r;
                case TokenKind::Star:  return l * r;
                case TokenKind::Slash: return (r != 0) ? (l / r) : 0;
                case TokenKind::Shl:   return l << r;
                case TokenKind::Shr:   return l >> r;
                default: break;
            }
        }
        ok = false;
        return 0;
    };
    bool ok = true;
    const int64_t w = evalConst(evalConst, *expr, ok);
    if (!ok || w < 1 || w > 64) {
        reportError("Bit width for bit[N]/sbit[N] must be a compile-time integer in range 1..64", expr->span);
        return 0;
    }
    return static_cast<uint8_t>(w);
}

TypeRef Parser::parseSingleTypeRef() {
    TypeRef type;
    const core::Span startSpan = peek().span;

    while (true) {
        if (match(TokenKind::KwLock)) {
            type.isExactType = true;
            continue;
        }
        if (isMemoryColorToken(peek().kind)) {
            type.memoryColor = advance().kind;
            continue;
        }
        break;
    }

    if (match(TokenKind::LParen)) {
        if (!check(TokenKind::RParen)) {
            TypeRef first = parseTypeRef(true);
            if (match(TokenKind::Comma)) {
                type.isTuple = true;
                type.typeArgs.push_back(std::move(first));
                do {
                    type.typeArgs.push_back(parseTypeRef(true));
                } while (match(TokenKind::Comma));
                expect(TokenKind::RParen, "Expected ')' after tuple type");
            } else {
                expect(TokenKind::RParen, "Expected ')' after parenthesized type");
                type = std::move(first);
            }
        } else {
            type.isTuple = true;
            expect(TokenKind::RParen, "Expected ')' after empty tuple type");
        }
    } else if (check(TokenKind::KwBit) || check(TokenKind::KwSbit)) {
        type.name = advance().lexeme;
        if (expect(TokenKind::LBracket, "Expected '[' after 'bit'/'sbit'")) {
            type.bitWidth = parseConstBitWidth();
            expect(TokenKind::RBracket, "Expected ']' after bit width");
        }
    } else if (match(TokenKind::KwThis)) {
        type.name = "this";
    } else if (isTypeStart(peek().kind)) {
        type.name = advance().lexeme;
        if (match(TokenKind::Less)) {
            if (match(TokenKind::Greater)) {
                type.isDiamond = true;
            } else {
                do {
                    type.typeArgs.push_back(parseTypeRef(true));
                } while (match(TokenKind::Comma));
                if (pendingGreater_) {
                    pendingGreater_ = false;
                } else if (match(TokenKind::Shr)) {
                    pendingGreater_ = true;
                } else {
                    expect(TokenKind::Greater, "Expected '>' after generic type arguments");
                }
            }
        }
    } else {
        reportError("Expected type name", peek().span);
    }

    while (!isAtEnd()) {
        if (check(TokenKind::LBracket) && peekNext().kind == TokenKind::RBracket) {
            advance();
            advance();
            type.isArray = true;
        } else if (match(TokenKind::At)) {
            if (match(TokenKind::LParen)) {
                do {
                    if (expect(TokenKind::Identifier, "Expected phase name after '@('")) {
                        type.phaseNames.push_back(previous().lexeme);
                    }
                } while (match(TokenKind::OrOr));
                expect(TokenKind::RParen, "Expected ')' after phase union");
            } else if (expect(TokenKind::Identifier, "Expected phase name after '@'")) {
                type.phaseNames.push_back(previous().lexeme);
            }
        } else if (match(TokenKind::Question)) {
            type.isNullable = true;
        } else if (match(TokenKind::Bang)) {
            type.isNonNull = true;
        } else if (match(TokenKind::Tilde)) {
            type.isExceptional = true;
        } else {
            break;
        }
    }

    type.span = mergeSpan(startSpan, previous().span);
    return type;
}

TypeRef Parser::parseTypeRef(bool allowUnion) {
    DepthGuard dg(recursionDepth_);
    if (!dg.ok) {
        reportError("Maximum nesting depth exceeded in type reference", peek().span);
        return TypeRef{};
    }
    auto parseIntersection = [&]() -> TypeRef {
        TypeRef first = parseSingleTypeRef();
        if (!allowUnion || !check(TokenKind::AndAnd)) {
            return first;
        }
        TypeRef inter;
        const core::Span startSpan = first.span;
        inter.isIntersection = true;
        inter.typeArgs.push_back(std::move(first));
        while (match(TokenKind::AndAnd)) {
            inter.typeArgs.push_back(parseSingleTypeRef());
        }
        inter.span = mergeSpan(startSpan, previous().span);
        return inter;
    };

    TypeRef first = parseIntersection();
    if (!allowUnion || !check(TokenKind::OrOr)) {
        return first;
    }
    TypeRef uni;
    const core::Span startSpan = first.span;
    uni.isUnion = true;
    uni.typeArgs.push_back(std::move(first));
    while (match(TokenKind::OrOr)) {
        uni.typeArgs.push_back(parseIntersection());
    }
    uni.span = mergeSpan(startSpan, previous().span);
    return uni;
}

StmtPtr Parser::parseBlock() {
    if (!expect(TokenKind::LBrace, "Expected '{' to start block")) {
        return nullptr;
    }
    const core::Span startSpan = previous().span;

    BlockStmt block;
    while (!check(TokenKind::RBrace) && !isAtEnd()) {
        const uint32_t before = current_;
        if (StmtPtr stmt = parseStatement()) {
            block.statements.push_back(std::move(stmt));
        } else {
            synchronize();
            if (current_ == before && !isAtEnd()) {
                advance();
            }
        }
    }

    expect(TokenKind::RBrace, "Expected '}' after block");
    return makeStmt(mergeSpan(startSpan, previous().span), std::move(block));
}

StmtPtr Parser::parseBlockOrArrow() {
    if (match(TokenKind::FatArrow)) {
        const core::Span startSpan = previous().span;
        StmtPtr single = parseStatement();
        if (!single) return nullptr;
        BlockStmt block;
        const core::Span bSpan = mergeSpan(startSpan, single->span);
        block.statements.push_back(std::move(single));
        return makeStmt(bSpan, std::move(block));
    }
    return parseBlock();
}

StmtPtr Parser::parseStatement(std::vector<Mark> leadingMarks) {
    DepthGuard dg(recursionDepth_);
    if (!dg.ok) {
        reportError("Maximum nesting depth exceeded in statement", peek().span);
        return nullptr;
    }
    if (leadingMarks.empty() && check(TokenKind::Star)) {
        leadingMarks = parseMarks();
    }

    auto attachMarks = [&](StmtPtr stmt) -> StmtPtr {
        if (stmt && !leadingMarks.empty()) {
            stmt->span = mergeSpan(leadingMarks.front().span, stmt->span);
            stmt->marks = std::move(leadingMarks);
        }
        return stmt;
    };

    if (check(TokenKind::LBrace))       return attachMarks(parseBlock());
    if (check(TokenKind::KwIf))         return attachMarks(parseIfStmt());
    if (check(TokenKind::KwWhile))      return attachMarks(parseWhileStmt());
    if (check(TokenKind::KwDo))         return attachMarks(parseDoWhileStmt());
    if (check(TokenKind::KwFor))        return attachMarks(parseForStmt(false));
    if (check(TokenKind::KwForReverse)) return attachMarks(parseForStmt(true));
    if (check(TokenKind::KwTry))        return attachMarks(parseTryStmt());
    if (check(TokenKind::KwDelete))     return attachMarks(parseDeleteStmt());
    if (check(TokenKind::KwReturn))     return attachMarks(parseReturnStmt());
    if (check(TokenKind::KwEnsure))     return attachMarks(parseEnsureStmt());
    if (check(TokenKind::KwDefer))      return attachMarks(parseDeferStmt());
    if (check(TokenKind::KwThat))       return attachMarks(parseThatStmt());
    if (check(TokenKind::KwWhen))       return attachMarks(parseWhenStmt());
    if (check(TokenKind::KwConstruct))  return attachMarks(parseConstructStmt());
    if (check(TokenKind::KwArena))      return attachMarks(parseArenaStmt());
    if (check(TokenKind::KwProvide))    return attachMarks(parseProvideStmt());
    if (isTupleUnpackStart())           return attachMarks(parseTupleUnpackStmt());

    if (check(TokenKind::KwBreak) || check(TokenKind::KwProceed) || check(TokenKind::KwLoop)) {
        return attachMarks(parseLoopControlStmt());
    }

    const bool isCopyVarDecl = check(TokenKind::KwCopy) &&
        peekNext().kind == TokenKind::Identifier &&
        (peekAt(2).kind == TokenKind::Colon || peekAt(2).kind == TokenKind::Assign || peekAt(2).kind == TokenKind::Semicolon);
    if ((isVarDeclModifier(peek().kind) && (!check(TokenKind::KwCopy) || isCopyVarDecl)) ||
        (check(TokenKind::Identifier) &&
         (peekNext().kind == TokenKind::Colon ||
          (peekNext().kind == TokenKind::Bang && peekAt(2).kind == TokenKind::Assign)))) {
        return attachMarks(parseVarDecl(true));
    }

    ExprPtr expr = parseExpression(Precedence::None);
    if (!expr) {
        return nullptr;
    }

    const core::Span exprSpan = expr->span;
    if (auto* bin = std::get_if<BinaryExpr>(&expr->node);
        bin && bin->op == TokenKind::Assign && match(TokenKind::Comma)) {
        std::vector<ExprPtr> elems;
        elems.push_back(std::move(bin->right));
        do {
            ExprPtr nextEl = parseExpression(Precedence::None);
            if (!nextEl) return nullptr;
            elems.push_back(std::move(nextEl));
        } while (match(TokenKind::Comma));
        const core::Span tupSpan = mergeSpan(elems.front()->span, elems.back()->span);
        bin->right = makeExpr(tupSpan, TupleExpr{.elements = std::move(elems)});
        expr->span = mergeSpan(exprSpan, bin->right->span);
    }
    if (endsWithBlockExpr(*expr)) {
        (void)match(TokenKind::Semicolon);
    } else if (const auto* bin = std::get_if<BinaryExpr>(&expr->node);
               bin && bin->op == TokenKind::Assign && endsWithBlockExpr(*bin->right)) {
        (void)match(TokenKind::Semicolon);
    } else {
        expect(TokenKind::Semicolon, "Expected ';' after expression");
    }

    return attachMarks(makeStmt(mergeSpan(exprSpan, previous().span), ExprStmt{
        .expr = std::move(expr)
    }));
}

StmtPtr Parser::parseVarDecl(bool expectSemicolon) {
    const core::Span startSpan = peek().span;
    VarDeclStmt decl;

    while (isVarDeclModifier(peek().kind)) {
        const TokenKind k = advance().kind;
        if (k == TokenKind::KwLock)             decl.isLock = true;
        else if (k == TokenKind::KwLink)        decl.isLink = true;
        else if (k == TokenKind::KwCopy)        decl.isCopy = true;
        else if (k == TokenKind::KwClassManage) decl.isClassManage = true;
        else if (k == TokenKind::KwLazy)        decl.isLazy = true;
        else                                    decl.memoryColor = k;
    }

    if (!expect(TokenKind::Identifier, "Expected variable name")) {
        return nullptr;
    }
    decl.name = previous().lexeme;

    if (match(TokenKind::Bang)) {
        decl.isNonNullName = true;
    }

    if (match(TokenKind::Colon)) {
        TypeRef firstType = parseTypeRef();
        if (expectSemicolon && match(TokenKind::Comma)) {
            TypeRef tupType;
            tupType.isTuple = true;
            tupType.span = firstType.span;
            tupType.typeArgs.push_back(std::move(firstType));
            do {
                tupType.typeArgs.push_back(parseTypeRef());
            } while (match(TokenKind::Comma));
            tupType.span = mergeSpan(tupType.span, tupType.typeArgs.back().span);
            decl.type = std::move(tupType);
        } else {
            decl.type = std::move(firstType);
        }
    }

    if (match(TokenKind::Assign)) {
        ExprPtr firstInit = parseExpression(Precedence::None);
        if (expectSemicolon && firstInit && match(TokenKind::Comma)) {
            std::vector<ExprPtr> elems;
            elems.push_back(std::move(firstInit));
            do {
                ExprPtr nextEl = parseExpression(Precedence::None);
                if (!nextEl) return nullptr;
                elems.push_back(std::move(nextEl));
            } while (match(TokenKind::Comma));
            const core::Span tupSpan = mergeSpan(elems.front()->span, elems.back()->span);
            decl.initializer = makeExpr(tupSpan, TupleExpr{.elements = std::move(elems)});
        } else {
            decl.initializer = std::move(firstInit);
        }
    }

    if (expectSemicolon) {
        if (decl.initializer && endsWithBlockExpr(*decl.initializer)) {
            (void)match(TokenKind::Semicolon);
        } else {
            expect(TokenKind::Semicolon, "Expected ';' after variable declaration");
        }
    }

    return makeStmt(mergeSpan(startSpan, previous().span), std::move(decl));
}

StmtPtr Parser::parseIfStmt() {
    const core::Span startSpan = advance().span;

    const bool prevDisallow = disallowBraceInit_;
    disallowBraceInit_ = true;
    ExprPtr cond = parseExpression(Precedence::None);
    disallowBraceInit_ = prevDisallow;
    if (!cond) return nullptr;
    StmtPtr body = parseBlockOrArrow();
    if (!body) return nullptr;

    IfStmt stmt;
    stmt.branches.push_back(IfBranch{
        .span = mergeSpan(startSpan, body->span),
        .condition = std::move(cond),
        .body = std::move(body)
    });

    while (match(TokenKind::KwElseIf)) {
        const core::Span branchStart = previous().span;
        const bool prevElifDisallow = disallowBraceInit_;
        disallowBraceInit_ = true;
        ExprPtr elifCond = parseExpression(Precedence::None);
        disallowBraceInit_ = prevElifDisallow;
        if (!elifCond) return nullptr;
        StmtPtr elifBody = parseBlockOrArrow();
        if (!elifBody) return nullptr;
        stmt.branches.push_back(IfBranch{
            .span = mergeSpan(branchStart, elifBody->span),
            .condition = std::move(elifCond),
            .body = std::move(elifBody)
        });
    }

    if (match(TokenKind::KwElse)) {
        stmt.elseBranch = parseBlockOrArrow();
        if (!stmt.elseBranch) return nullptr;
    }

    if (match(TokenKind::KwAfter)) {
        stmt.afterBranch = parseBlock();
        if (!stmt.afterBranch) return nullptr;
    }

    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseWhileStmt() {
    const core::Span startSpan = advance().span;

    WhileStmt stmt;
    stmt.condition = parseExpression(Precedence::None);
    if (!stmt.condition) return nullptr;
    if (!expect(TokenKind::KwDo, "Expected 'do' after while condition")) return nullptr;

    stmt.body = parseBlockOrArrow();
    if (!stmt.body) return nullptr;

    if (match(TokenKind::KwElse)) {
        stmt.elseBranch = parseBlockOrArrow();
        if (!stmt.elseBranch) return nullptr;
    }
    if (match(TokenKind::KwAfter)) {
        stmt.afterBranch = parseBlock();
        if (!stmt.afterBranch) return nullptr;
    }

    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseDoWhileStmt() {
    const core::Span startSpan = advance().span;

    DoWhileStmt stmt;
    stmt.body = parseBlock();
    if (!stmt.body) return nullptr;

    if (!expect(TokenKind::KwWhile, "Expected 'while' after 'do' block")) return nullptr;

    stmt.condition = parseExpression(Precedence::None);
    if (!stmt.condition) return nullptr;

    if (match(TokenKind::KwElse)) {
        reportError("'do-while' loop always executes at least once and cannot have an 'else' branch", previous().span);
        (void)parseBlock();
    }

    if (match(TokenKind::KwAfter)) {
        stmt.afterBranch = parseBlock();
        if (!stmt.afterBranch) return nullptr;
    } else {
        expect(TokenKind::Semicolon, "Expected ';' or 'after' after 'do-while' condition");
    }

    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseForStmt(bool isReverse) {
    const core::Span startSpan = advance().span;

    if (isReverse || (check(TokenKind::Identifier) && peekNext().kind == TokenKind::KwIn)) {
        ForInStmt stmt;
        stmt.isReverse = isReverse;

        if (!expect(TokenKind::Identifier, "Expected loop variable name")) return nullptr;
        stmt.varName = previous().lexeme;
        if (!expect(TokenKind::KwIn, "Expected 'in' after loop variable")) return nullptr;

        stmt.startOrIterable = parseExpression(Precedence::Ternary);
        if (!stmt.startOrIterable) return nullptr;

        if (match(TokenKind::DotDot)) {
            stmt.isExclusive = false;
            stmt.rangeEnd = parseExpression(Precedence::Ternary);
            if (!stmt.rangeEnd) return nullptr;
        } else if (match(TokenKind::DotDotLess)) {
            stmt.isExclusive = true;
            stmt.rangeEnd = parseExpression(Precedence::Ternary);
            if (!stmt.rangeEnd) return nullptr;
        }

        if (match(TokenKind::KwStep)) {
            stmt.step = parseExpression(Precedence::None);
            if (!stmt.step) return nullptr;
        }

        stmt.body = parseBlockOrArrow();
        if (!stmt.body) return nullptr;

        if (match(TokenKind::KwElse)) {
            stmt.elseBranch = parseBlockOrArrow();
            if (!stmt.elseBranch) return nullptr;
        }
        if (match(TokenKind::KwAfter)) {
            stmt.afterBranch = parseBlock();
            if (!stmt.afterBranch) return nullptr;
        }

        return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
    }

    ForCStmt stmt;
    if (isVarDeclModifier(peek().kind) ||
        (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Colon)) {
        stmt.init = parseVarDecl(false);
    } else {
        ExprPtr initExpr = parseExpression(Precedence::None);
        if (!initExpr) return nullptr;
        const core::Span s = initExpr->span;
        stmt.init = makeStmt(s, ExprStmt{.expr = std::move(initExpr)});
    }
    if (!stmt.init) return nullptr;

    if (!expect(TokenKind::Comma, "Expected ',' after 'for' initializer")) return nullptr;

    stmt.condition = parseExpression(Precedence::None);
    if (!stmt.condition) return nullptr;

    if (match(TokenKind::Comma)) {
        stmt.step = parseExpression(Precedence::None);
        if (!stmt.step) return nullptr;
    }

    stmt.body = parseBlockOrArrow();
    if (!stmt.body) return nullptr;

    if (match(TokenKind::KwElse)) {
        stmt.elseBranch = parseBlockOrArrow();
        if (!stmt.elseBranch) return nullptr;
    }
    if (match(TokenKind::KwAfter)) {
        stmt.afterBranch = parseBlock();
        if (!stmt.afterBranch) return nullptr;
    }

    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseTryStmt() {
    const core::Span startSpan = advance().span;
    TryStmt stmt;

    if (match(TokenKind::Identifier)) {
        stmt.errorVar = previous().lexeme;
    }

    stmt.body = parseBlock();
    if (!stmt.body) return nullptr;

    while (match(TokenKind::KwElseIf)) {
        const core::Span branchStart = previous().span;
        if (!stmt.errorVar) {
            reportError("'else-if' catch clause requires a 'try' variable", branchStart);
        }
        ExprPtr cond = parseExpression(Precedence::None);
        if (!cond) return nullptr;
        StmtPtr body = parseBlock();
        if (!body) return nullptr;
        stmt.catches.push_back(IfBranch{
            .span = mergeSpan(branchStart, body->span),
            .condition = std::move(cond),
            .body = std::move(body)
        });
    }

    if (match(TokenKind::KwElse)) {
        stmt.elseBranch = parseBlock();
        if (!stmt.elseBranch) return nullptr;
    }

    if (match(TokenKind::KwAfter)) {
        stmt.afterBranch = parseBlock();
        if (!stmt.afterBranch) return nullptr;
    }

    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseDeleteStmt() {
    const core::Span startSpan = advance().span;
    ExprPtr target = parseExpression(Precedence::None);
    if (!target) return nullptr;
    expect(TokenKind::Semicolon, "Expected ';' after 'delete' statement");
    return makeStmt(mergeSpan(startSpan, previous().span), DeleteStmt{
        .target = std::move(target)
    });
}

StmtPtr Parser::parseReturnStmt() {
    const core::Span startSpan = advance().span;

    ReturnStmt stmt;
    if (!check(TokenKind::Semicolon)) {
        do {
            ExprPtr value = parseExpression(Precedence::None);
            if (!value) return nullptr;
            stmt.values.push_back(std::move(value));
        } while (match(TokenKind::Comma));
    }

    if (!expect(TokenKind::Semicolon, "Expected ';' after return statement")) return nullptr;
    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseLoopControlStmt() {
    const core::Span startSpan = peek().span;
    LoopControlStmt stmt{};

    if (match(TokenKind::KwLoop)) {
        if (match(TokenKind::Caret)) {
            if (expect(TokenKind::IntLiteral, "Expected loop nesting index after '^'")) {
                stmt.loopIndex = previous().lexeme;
            }
        }
        expect(TokenKind::Dot, "Expected '.' after 'loop'");
        if (match(TokenKind::KwBreak) || match(TokenKind::KwProceed)) {
            stmt.kind = previous().kind;
        } else {
            reportError("Expected 'break' or 'proceed' after 'loop.'", peek().span);
            return nullptr;
        }
    } else {
        stmt.kind = advance().kind;
    }

    expect(TokenKind::Semicolon, "Expected ';' after loop control statement");
    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseEnsureStmt() {
    const core::Span startSpan = advance().span;
    ExprPtr cond = parseExpression(Precedence::None);
    if (!cond) return nullptr;
    expect(TokenKind::Semicolon, "Expected ';' after 'ensure' condition");
    return makeStmt(mergeSpan(startSpan, previous().span), EnsureStmt{
        .condition = std::move(cond)
    });
}

StmtPtr Parser::parseDeferStmt() {
    const core::Span startSpan = advance().span;
    DeferStmt stmt;

    if (check(TokenKind::KwReturn)) {
        advance();
        stmt.kind = DeferKind::Return;
    } else if (check(TokenKind::Identifier) && peek().lexeme == "always") {
        advance();
        stmt.kind = DeferKind::Always;
    } else if (check(TokenKind::Identifier) && peek().lexeme == "exception") {
        advance();
        stmt.kind = DeferKind::Exception;
    }

    if (check(TokenKind::LBrace)) {
        stmt.body = parseBlock();
    } else {
        ExprPtr inlineExpr = parseExpression(Precedence::None);
        if (!inlineExpr) return nullptr;
        expect(TokenKind::Semicolon, "Expected ';' after inline 'defer' expression");
        const core::Span es = inlineExpr->span;
        stmt.body = makeStmt(es, ExprStmt{.expr = std::move(inlineExpr)});
    }
    if (!stmt.body) return nullptr;
    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseThatStmt() {
    const core::Span startSpan = advance().span;
    ExprPtr val = parseExpression(Precedence::None);
    if (!val) return nullptr;
    expect(TokenKind::Semicolon, "Expected ';' after 'that' expression");
    return makeStmt(mergeSpan(startSpan, previous().span), ThatStmt{.value = std::move(val)});
}

std::vector<WhenBranch> Parser::parseWhenBranches() {
    std::vector<WhenBranch> branches;
    if (!expect(TokenKind::LBrace, "Expected '{' after 'when' subject")) {
        return branches;
    }

    while (!check(TokenKind::RBrace) && !isAtEnd()) {
        const core::Span brStart = peek().span;
        WhenBranch br;

        if (check(TokenKind::Identifier) && peek().lexeme == "other") {
            advance();
            br.isOther = true;
        } else if (match(TokenKind::KwAs)) {
            if (match(TokenKind::At)) {
                if (expect(TokenKind::Identifier, "Expected phase name after 'as @'")) {
                    br.phasePattern = previous().lexeme;
                }
            } else {
                br.typePattern = parseTypeRef(false);
                if (check(TokenKind::Identifier) && peek().lexeme != "if") {
                    br.typeBinding = advance().lexeme;
                }
            }
        } else {
            do {
                ExprPtr pat = parseExpression(Precedence::Ternary);
                if (!pat) break;
                if (match(TokenKind::DotDot) || match(TokenKind::DotDotLess)) {
                    const bool isExcl = (previous().kind == TokenKind::DotDotLess);
                    ExprPtr endExpr = parseExpression(Precedence::Ternary);
                    if (endExpr) {
                        const core::Span rs = mergeSpan(pat->span, endExpr->span);
                        pat = makeExpr(rs, RangeExpr{
                            .start = std::move(pat),
                            .end = std::move(endExpr),
                            .isExclusive = isExcl
                        });
                    }
                }
                br.patterns.push_back(std::move(pat));
            } while (match(TokenKind::Comma));
        }

        if (match(TokenKind::KwIf)) {
            br.guard = parseExpression(Precedence::None);
        }

        if (match(TokenKind::FatArrow)) {
            br.exprBody = parseExpression(Precedence::None);
            expect(TokenKind::Semicolon, "Expected ';' after 'when' branch expression");
        } else {
            br.body = parseBlock();
            (void)match(TokenKind::Semicolon);
        }

        br.span = mergeSpan(brStart, previous().span);
        branches.push_back(std::move(br));
    }

    expect(TokenKind::RBrace, "Expected '}' after 'when' branches");
    return branches;
}

StmtPtr Parser::parseWhenStmt() {
    const core::Span startSpan = advance().span;
    ExprPtr subject = parseExpression(Precedence::None);
    if (!subject) return nullptr;
    std::vector<WhenBranch> branches = parseWhenBranches();
    (void)match(TokenKind::Semicolon);
    return makeStmt(mergeSpan(startSpan, previous().span), WhenStmt{
        .subject = std::move(subject),
        .branches = std::move(branches)
    });
}

StmtPtr Parser::parseConstructStmt() {
    const core::Span startSpan = advance().span;
    ConstructStmt stmt;
    if (expect(TokenKind::Identifier, "Expected base class name after 'construct'")) {
        stmt.baseName = previous().lexeme;
    }
    if (match(TokenKind::Caret)) {
        if (match(TokenKind::IntLiteral) || match(TokenKind::StringLiteral)) {
            stmt.unifier = previous().lexeme;
        } else {
            reportError("Expected constructor unifier after '^'", peek().span);
        }
    }
    if (match(TokenKind::LeftArrow)) {
        bool seenNamed = false;
        do {
            const core::Span argStart = peek().span;
            std::optional<std::string_view> argName;
            if (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Colon) {
                argName = advance().lexeme;
                advance();
                seenNamed = true;
            } else if (seenNamed) {
                reportError("Positional argument cannot follow a named argument", peek().span);
            }
            ExprPtr val = parseExpression(Precedence::FlowCall);
            if (!val) break;
            const core::Span argSpan = mergeSpan(argStart, val->span);
            stmt.args.push_back(CallArg{.name = argName, .value = std::move(val), .span = argSpan});
        } while (match(TokenKind::Comma));
    }
    expect(TokenKind::Semicolon, "Expected ';' after 'construct' statement");
    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseArenaStmt() {
    const core::Span startSpan = advance().span;
    ExprPtr sizeExpr = parseExpression(Precedence::None);
    if (!sizeExpr) return nullptr;
    StmtPtr body = parseBlock();
    if (!body) return nullptr;
    return makeStmt(mergeSpan(startSpan, previous().span), ArenaStmt{
        .sizeExpr = std::move(sizeExpr),
        .body = std::move(body)
    });
}

StmtPtr Parser::parseProvideStmt() {
    const core::Span startSpan = advance().span;
    ProvideStmt stmt;
    do {
        const core::Span eStart = peek().span;
        ProvideEntry entry;
        if (expect(TokenKind::Identifier, "Expected provided variable name or path")) {
            entry.path.push_back(previous().lexeme);
            while (match(TokenKind::Dot)) {
                if (expect(TokenKind::Identifier, "Expected path segment in 'provide'")) {
                    entry.path.push_back(previous().lexeme);
                }
            }
        }
        if (match(TokenKind::LeftArrow)) {
            entry.value = parseExpression(Precedence::FlowCall);
        } else if (entry.path.size() == 1) {
            entry.value = makeExpr(eStart, IdentExpr{.name = entry.path[0]});
        } else {
            reportError("Qualified 'provide' path requires '<- expr'", peek().span);
        }
        entry.span = mergeSpan(eStart, previous().span);
        stmt.entries.push_back(std::move(entry));
    } while (match(TokenKind::Comma));

    stmt.body = parseBlock();
    if (!stmt.body) return nullptr;
    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

StmtPtr Parser::parseTupleUnpackStmt() {
    const core::Span startSpan = peek().span;
    TupleUnpackStmt stmt;
    do {
        const core::Span tStart = peek().span;
        if (!expect(TokenKind::Identifier, "Expected variable name in tuple unpacking")) return nullptr;
        const std::string_view name = previous().lexeme;
        std::optional<TypeRef> type;
        if (match(TokenKind::Colon)) {
            type = parseTypeRef();
        }
        stmt.targets.push_back(TupleUnpackTarget{
            .name = name,
            .type = std::move(type),
            .span = mergeSpan(tStart, previous().span)
        });
    } while (match(TokenKind::Comma));

    if (!expect(TokenKind::Assign, "Expected '=' in tuple unpacking")) return nullptr;
    stmt.initializer = parseExpression(Precedence::None);
    if (!stmt.initializer) return nullptr;
    expect(TokenKind::Semicolon, "Expected ';' after tuple unpacking");
    return makeStmt(mergeSpan(startSpan, previous().span), std::move(stmt));
}

ExprPtr Parser::parseLambdaExpr(core::Span openParenSpan) {
    LambdaExpr lam;
    do {
        const core::Span mStart = peek().span;
        LambdaMethod lm;

        if (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Colon) {
            lm.name = advance().lexeme;
            advance();
        }

        if (!expect(TokenKind::LBracket, "Expected '[' for lambda parameter list")) return nullptr;
        if (!check(TokenKind::RBracket)) {
            do {
                if (expect(TokenKind::Identifier, "Expected lambda parameter name")) {
                    lm.params.push_back(previous().lexeme);
                }
            } while (match(TokenKind::Comma));
        }
        if (!expect(TokenKind::RBracket, "Expected ']' after lambda parameters")) return nullptr;
        if (!expect(TokenKind::FatArrow, "Expected '=>' in lambda")) return nullptr;

        if (check(TokenKind::LBrace)) {
            lm.body = parseBlock();
        } else {
            lm.exprBody = parseExpression(Precedence::None);
        }

        lm.span = mergeSpan(mStart, previous().span);
        lam.methods.push_back(std::move(lm));
    } while (match(TokenKind::Comma));

    if (!expect(TokenKind::RParen, "Expected ')' after lambda expression")) return nullptr;
    return makeExpr(mergeSpan(openParenSpan, previous().span), std::move(lam));
}

ExprPtr Parser::parseBareLambdaExpr() {
    const core::Span startSpan = previous().span;
    LambdaExpr lam;
    LambdaMethod lm;
    if (!check(TokenKind::RBracket)) {
        do {
            if (expect(TokenKind::Identifier, "Expected lambda parameter name")) {
                lm.params.push_back(previous().lexeme);
            }
        } while (match(TokenKind::Comma));
    }
    if (!expect(TokenKind::RBracket, "Expected ']' after lambda parameters")) return nullptr;
    if (!expect(TokenKind::FatArrow, "Expected '=>' in lambda")) return nullptr;

    if (check(TokenKind::LBrace)) {
        lm.body = parseBlock();
    } else {
        const bool prevBare = inBareLambda_;
        inBareLambda_ = true;
        lm.exprBody = parseExpression(Precedence::Ternary);
        inBareLambda_ = prevBare;
    }
    lm.span = mergeSpan(startSpan, previous().span);
    lam.methods.push_back(std::move(lm));
    return makeExpr(lm.span, std::move(lam));
}

ExprPtr Parser::parseWhenExpr() {
    const core::Span startSpan = previous().span;
    ExprPtr subject = parseExpression(Precedence::None);
    if (!subject) return nullptr;
    std::vector<WhenBranch> branches = parseWhenBranches();
    return makeExpr(mergeSpan(startSpan, previous().span), WhenExpr{
        .subject = std::move(subject),
        .branches = std::move(branches)
    });
}

ExprPtr Parser::parseStringWithInterpolation(const Token& strTok) {
    const std::string_view raw = strTok.lexeme;
    if (raw.find("$[") == std::string_view::npos) {
        return makeExpr(strTok.span, LiteralExpr{.kind = TokenKind::StringLiteral, .value = raw});
    }

    const bool isMultiline = (raw.size() >= 6 && raw.starts_with("\"\"\"") && raw.ends_with("\"\"\""));
    const size_t delimLen = isMultiline ? 3 : 1;
    if (raw.size() < delimLen * 2) {
        return makeExpr(strTok.span, LiteralExpr{.kind = TokenKind::StringLiteral, .value = raw});
    }

    const std::string_view inner = raw.substr(delimLen, raw.size() - delimLen * 2);
    std::vector<ExprPtr> parts;
    size_t pos = 0;

    auto pushRawChunk = [&](size_t start, size_t len) {
        if (len == 0 && !parts.empty()) return;
        std::string_view sv = (len == 0) ? std::string_view("\"\"") : inner.substr(start, len);
        parts.push_back(makeExpr(strTok.span, LiteralExpr{.kind = TokenKind::StringLiteral, .value = sv}));
    };

    while (pos < inner.size()) {
        const size_t interp = inner.find("$[", pos);
        if (interp == std::string_view::npos) {
            pushRawChunk(pos, inner.size() - pos);
            break;
        }
        if (interp > pos) {
            pushRawChunk(pos, interp - pos);
        } else if (parts.empty()) {
            pushRawChunk(0, 0);
        }

        size_t exprStart = interp + 2;
        int depth = 1;
        size_t i = exprStart;
        while (i < inner.size() && depth > 0) {
            if (inner[i] == '"') {
                ++i;
                while (i < inner.size()) {
                    if (inner[i] == '\\' && i + 1 < inner.size()) {
                        i += 2;
                        continue;
                    }
                    if (inner[i] == '"') {
                        ++i;
                        break;
                    }
                    ++i;
                }
                continue;
            }
            if (inner[i] == '[') ++depth;
            else if (inner[i] == ']') --depth;
            if (depth > 0) ++i;
        }
        if (depth != 0) {
            reportError("Unterminated string interpolation '$['", strTok.span);
            break;
        }

        const size_t srcOffset = strTok.span.offset + delimLen + exprStart;
        const size_t exprLen = i - exprStart;
        if (srcOffset + exprLen <= source_.size()) {
            const std::string_view exprSrc = source_.substr(srcOffset, exprLen);
            Lexer subLex(exprSrc);
            const LexResult lr = subLex.tokenize();
            if (!lr.errors.empty()) {
                reportError("Lex error in string interpolation: " + lr.errors.front().message, strTok.span);
            } else {
                uint32_t baseLine = strTok.span.line;
                uint32_t baseCol = strTok.span.column;
                for (size_t s = strTok.span.offset; s < srcOffset && s < source_.size(); ++s) {
                    if (source_[s] == '\n') {
                        ++baseLine;
                        baseCol = 1;
                    } else {
                        ++baseCol;
                    }
                }
                auto subTokens = lr.tokens;
                for (auto& tk : subTokens) {
                    tk.span.offset += static_cast<uint32_t>(srcOffset);
                    if (tk.span.line == 1) tk.span.column += baseCol - 1;
                    tk.span.line += baseLine - 1;
                }
                Parser subParser(subTokens, source_);
                if (ExprPtr subExpr = subParser.parseExpression(Precedence::None)) {
                    parts.push_back(std::move(subExpr));
                }
                if (subParser.hasErrors()) {
                    reportError("Parse error in string interpolation: " + subParser.errors().front().message, strTok.span);
                }
            }
        }
        pos = i + 1;
    }

    if (parts.empty()) {
        return makeExpr(strTok.span, LiteralExpr{.kind = TokenKind::StringLiteral, .value = "\"\""});
    }
    ExprPtr acc = std::move(parts[0]);
    for (size_t k = 1; k < parts.size(); ++k) {
        acc = makeExpr(strTok.span, BinaryExpr{
            .left = std::move(acc),
            .op = TokenKind::Plus,
            .right = std::move(parts[k])
        });
    }
    return acc;
}

Precedence Parser::infixPrecedence(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::Assign:
        case TokenKind::PlusEq:
        case TokenKind::MinusEq:
        case TokenKind::StarEq:
        case TokenKind::SlashEq:
        case TokenKind::PercentEq:
        case TokenKind::ShlEq:
        case TokenKind::ShrEq:
        case TokenKind::QuestionEq:
            return Precedence::Assign;

        case TokenKind::DotDot:
            return Precedence::Cascade;

        case TokenKind::LeftArrow:
            return Precedence::FlowCall;

        case TokenKind::QuestionQuestion:
            return Precedence::NullCoalesce;

        case TokenKind::OrOr:
            return Precedence::Or;

        case TokenKind::AndAnd:
            return Precedence::And;

        case TokenKind::Pipe:
            return Precedence::BitOr;

        case TokenKind::Amp:
            return Precedence::BitAnd;

        case TokenKind::EqEq:
        case TokenKind::BangEq:
            return Precedence::Equality;

        case TokenKind::Less:
        case TokenKind::LessEq:
        case TokenKind::Greater:
        case TokenKind::GreaterEq:
            return Precedence::Comparison;

        case TokenKind::Shl:
        case TokenKind::Shr:
            return Precedence::Shift;

        case TokenKind::Plus:
        case TokenKind::Minus:
            return Precedence::Term;

        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Percent:
            return Precedence::Factor;

        case TokenKind::Power:
            return Precedence::Power;

        case TokenKind::KwAs:
            return Precedence::Cast;

        case TokenKind::Dot:
        case TokenKind::Question:
        case TokenKind::LParen:
        case TokenKind::LBracket:
        case TokenKind::Caret:
        case TokenKind::Tilde:
        case TokenKind::PlusPlus:
        case TokenKind::MinusMinus:
            return Precedence::Postfix;

        default:
            return Precedence::None;
    }
}

bool Parser::isRightAssociative(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::Power:
        case TokenKind::QuestionQuestion:
        case TokenKind::Assign:
        case TokenKind::PlusEq:
        case TokenKind::MinusEq:
        case TokenKind::StarEq:
        case TokenKind::SlashEq:
        case TokenKind::PercentEq:
        case TokenKind::ShlEq:
        case TokenKind::ShrEq:
        case TokenKind::QuestionEq:
            return true;
        default:
            return false;
    }
}

    bool Parser::isWordToken(const Token& tok) noexcept {
    if (tok.kind == TokenKind::Identifier) {
        return true;
    }
    if (tok.kind == TokenKind::Eof || tok.kind == TokenKind::Invalid || tok.lexeme.empty()) {
        return false;
    }
    const auto c = static_cast<unsigned char>(tok.lexeme.front());
    return std::isalpha(c) != 0 || c == '_';
}

    std::string_view Parser::parseHyphenatedWord(bool allowKeywords) {
    auto validWord = [&](const Token& tok) noexcept {
        return allowKeywords ? isWordToken(tok) : (tok.kind == TokenKind::Identifier);
    };

    if (!validWord(peek())) {
        return {};
    }

    const Token& first = advance();
    const Token* last = &first;

    while (check(TokenKind::Minus) &&
           validWord(peekNext()) &&
           isAdjacent(*last, peek()) &&
           isAdjacent(peek(), peekNext())) {
        advance();
        advance();
        last = &previous();
           }

    if (last == &first) {
        return first.lexeme;
    }

    const uint32_t end = last->span.offset + last->span.length;
    if (end > source_.size()) {
        return first.lexeme;
    }

    return source_.substr(first.span.offset, end - first.span.offset);
}

ExprPtr Parser::parseExpression(Precedence minPrec) {
    DepthGuard dg(recursionDepth_);
    if (!dg.ok) {
        reportError("Maximum nesting depth exceeded in expression", peek().span);
        return nullptr;
    }
    ExprPtr left = parsePrefix();
    if (!left) {
        return nullptr;
    }

    while (!isAtEnd()) {
        if (inMarkArg_ && peek().kind == TokenKind::Star &&
            peek().span.line > previous().span.line) {
            break;
            }
        if ((peek().kind == TokenKind::Dot || peek().kind == TokenKind::Question) &&
            peek().span.line > previous().span.line) {
            if (inBareLambda_) {
                break;
            }
            if (inFlowCallArg_) {
                const TokenKind prevK = previous().kind;
                const bool isPrevLiteralOrClose =
                    prevK == TokenKind::IntLiteral || prevK == TokenKind::FloatLiteral ||
                    prevK == TokenKind::StringLiteral ||
                    prevK == TokenKind::KwTrue || prevK == TokenKind::KwFalse ||
                    prevK == TokenKind::KwNull || prevK == TokenKind::RBrace ||
                    prevK == TokenKind::RParen || prevK == TokenKind::RBracket;
                if (peekAt(2).kind == TokenKind::LeftArrow || isPrevLiteralOrClose) {
                    break;
                }
            }
        }
        Precedence prec = infixPrecedence(peek().kind);
        if (peek().kind == TokenKind::Question && !isNullSafeMemberAtCurrent()) {
            prec = Precedence::Ternary;
        }
        if (prec == Precedence::None || prec < minPrec) {
            break;
        }

        left = parseInfix(std::move(left), prec);
        if (!left) {
            return nullptr;
        }
    }

    return left;
}

ExprPtr Parser::parsePrefix() {
    if (isAtEnd()) {
        reportError("Unexpected end of input while expecting expression", peek().span);
        return nullptr;
    }

    if (check(TokenKind::KwWhile) || check(TokenKind::KwDo) ||
        check(TokenKind::KwFor) || check(TokenKind::KwForReverse)) {
        StmtPtr loop = nullptr;
        if (check(TokenKind::KwWhile))      loop = parseWhileStmt();
        else if (check(TokenKind::KwDo))    loop = parseDoWhileStmt();
        else if (check(TokenKind::KwFor))   loop = parseForStmt(false);
        else                                loop = parseForStmt(true);
        if (!loop) return nullptr;
        const core::Span s = loop->span;
        return makeExpr(s, LoopExpr{.loop = std::move(loop)});
    }

    const Token& tok = advance();
    switch (tok.kind) {
        case TokenKind::StringLiteral:
            return parseStringWithInterpolation(tok);

        case TokenKind::KwWhen:
            return parseWhenExpr();

        case TokenKind::IntLiteral:
        case TokenKind::FloatLiteral:
        case TokenKind::KwTrue:
        case TokenKind::KwFalse:
        case TokenKind::KwNull:
        case TokenKind::KwAny:
            return makeExpr(tok.span, LiteralExpr{
                .kind = tok.kind,
                .value = tok.lexeme
            });

        case TokenKind::Identifier:
            if (isBuiltinOpName(tok.lexeme) && check(TokenKind::LParen)) {
                return parseBuiltinOp(tok);
            }
            return makeExpr(tok.span, IdentExpr{.name = tok.lexeme});

        case TokenKind::KwThis:
            return makeExpr(tok.span, IdentExpr{.name = tok.lexeme});

        case TokenKind::KwCopy: {
            ExprPtr operand = parseExpression(Precedence::Unary);
            if (!operand) return nullptr;
            std::vector<CallArg> fieldInits;
            if (!disallowBraceInit_ && check(TokenKind::LBrace)) {
                fieldInits = parseFieldInitBlock();
            }
            const core::Span span = mergeSpan(tok.span, previous().span);
            return makeExpr(span, CopyExpr{.operand = std::move(operand), .fieldInits = std::move(fieldInits)});
        }

        case TokenKind::KwWait: {
            ExprPtr operand = parseExpression(Precedence::Unary);
            if (!operand) return nullptr;
            const core::Span span = mergeSpan(tok.span, operand->span);
            return makeExpr(span, WaitExpr{.operand = std::move(operand)});
        }

        case TokenKind::KwFun: {
            ExprPtr target = parseExpression(Precedence::Unary);
            if (!target) return nullptr;
            const core::Span span = mergeSpan(tok.span, target->span);
            return makeExpr(span, FunExpr{.target = std::move(target)});
        }

        case TokenKind::KwAs: {
            TypeRef target = parseTypeRef(false);
            std::optional<std::string_view> binding;
            if (check(TokenKind::Identifier) && peek().lexeme != "if") {
                binding = advance().lexeme;
            }
            const core::Span endSpan = binding ? previous().span : target.span;
            return makeExpr(mergeSpan(tok.span, endSpan), CastExpr{
                .expr = nullptr,
                .targetType = std::move(target),
                .binding = binding
            });
        }

        case TokenKind::LBracket: {
            if (isBareLambdaAtBracket()) {
                return parseBareLambdaExpr();
            }
            return parseArrayLiteral();
        }

        case TokenKind::KwNew: {
            const bool hasExplicitType =
                isTypeStart(peek().kind) ||
                peek().kind == TokenKind::KwLock ||
                isMemoryColorToken(peek().kind) ||
                peek().kind == TokenKind::KwBit ||
                peek().kind == TokenKind::KwSbit;
            bool isInferred = false;
            TypeRef type{};
            ExprPtr arraySize;
            if (hasExplicitType) {
                type = parseTypeRef();
                if (match(TokenKind::LBracket)) {
                    arraySize = parseExpression(Precedence::None);
                    expect(TokenKind::RBracket, "Expected ']' after array size expression");
                }
            } else {
                isInferred = true;
                type.span = tok.span;
            }
            std::optional<std::string_view> unifier;
            if (match(TokenKind::Caret)) {
                if (match(TokenKind::IntLiteral) || match(TokenKind::StringLiteral)) {
                    unifier = previous().lexeme;
                } else {
                    reportError("Expected constructor unifier after '^'", peek().span);
                }
            }
            std::vector<CallArg> fieldInits;
            if (!arraySize && !disallowBraceInit_ && check(TokenKind::LBrace)) {
                fieldInits = parseFieldInitBlock();
            }
            return makeExpr(mergeSpan(tok.span, previous().span), NewExpr{
                .type = std::move(type),
                .unifier = unifier,
                .arraySize = std::move(arraySize),
                .fieldInits = std::move(fieldInits),
                .isInferredType = isInferred
            });
        }

        case TokenKind::LParen: {
            if (isLambdaAtParen()) {
                return parseLambdaExpr(tok.span);
            }
            ExprPtr inner = parseExpression(Precedence::None);
            if (!inner) return nullptr;
            if (match(TokenKind::Comma)) {
                std::vector<ExprPtr> elems;
                elems.push_back(std::move(inner));
                do {
                    ExprPtr nextEl = parseExpression(Precedence::None);
                    if (!nextEl) return nullptr;
                    elems.push_back(std::move(nextEl));
                } while (match(TokenKind::Comma));
                if (!expect(TokenKind::RParen, "Expected ')' after tuple elements")) return nullptr;
                return makeExpr(mergeSpan(tok.span, previous().span), TupleExpr{
                    .elements = std::move(elems)
                });
            }
            if (!expect(TokenKind::RParen, "Expected ')' after expression")) return nullptr;
            return makeExpr(mergeSpan(tok.span, previous().span), GroupingExpr{
                .inner = std::move(inner)
            });
        }

        case TokenKind::Minus:
        case TokenKind::Bang:
        case TokenKind::PlusPlus:
        case TokenKind::MinusMinus: {
            ExprPtr operand = parseExpression(Precedence::Unary);
            if (!operand) return nullptr;
            const core::Span span = mergeSpan(tok.span, operand->span);
            return makeExpr(span, UnaryExpr{
                .op = tok.kind,
                .operand = std::move(operand),
                .isPostfix = false
            });
        }

        default:
            reportError("Expected expression", tok.span);
            return nullptr;
    }
}

ExprPtr Parser::parseInfix(ExprPtr left, Precedence prec) {
    if (check(TokenKind::Question) && !isNullSafeMemberAtCurrent()) {
        advance();
        ExprPtr thenExpr = parseExpression(Precedence::None);
        if (!thenExpr) return nullptr;
        if (!expect(TokenKind::Colon, "Expected ':' in ternary expression")) return nullptr;
        ExprPtr elseExpr = parseExpression(Precedence::Ternary);
        if (!elseExpr) return nullptr;
        const core::Span span = mergeSpan(left->span, elseExpr->span);
        return makeExpr(span, TernaryExpr{
            .condition = std::move(left),
            .thenExpr = std::move(thenExpr),
            .elseExpr = std::move(elseExpr)
        });
    }

    const Token& op = advance();
    switch (op.kind) {
        case TokenKind::LParen: {
            reportError("Method calls cannot use '()'; pass arguments via '<-' or omit '()' for zero-argument calls", op.span);
            int depth = 1;
            while (!isAtEnd() && depth > 0) {
                if (check(TokenKind::LParen))      ++depth;
                else if (check(TokenKind::RParen)) --depth;
                advance();
            }
            return left;
        }
        case TokenKind::LeftArrow:
            return parseFlowCall(std::move(left));
        case TokenKind::DotDot:
            return parseCascade(std::move(left));
        case TokenKind::LBracket:
            return parseIndex(std::move(left));
        case TokenKind::Dot:
            return parseMember(std::move(left), false);
        case TokenKind::Question:
            return parseMember(std::move(left), true);
        case TokenKind::Tilde: {
            const core::Span span = mergeSpan(left->span, op.span);
            return makeExpr(span, ExceptionalWrapExpr{.inner = std::move(left)});
        }
        case TokenKind::KwAs: {
            TypeRef target = parseTypeRef(false);
            std::optional<std::string_view> binding;
            if (check(TokenKind::Identifier)) {
                binding = advance().lexeme;
            }
            const core::Span endSpan = binding ? previous().span : target.span;
            const core::Span span = mergeSpan(left->span, endSpan);
            return makeExpr(span, CastExpr{
                .expr = std::move(left),
                .targetType = std::move(target),
                .binding = binding
            });
        }
        case TokenKind::Caret: {
            if (!match(TokenKind::IntLiteral) && !match(TokenKind::StringLiteral)) {
                reportError("Expected unifier after '^'", peek().span);
                return nullptr;
            }
            const Token& uniTok = previous();
            const core::Span span = mergeSpan(left->span, uniTok.span);
            return makeExpr(span, UnifierExpr{
                .target = std::move(left),
                .unifier = uniTok.lexeme
            });
        }
        case TokenKind::PlusPlus:
        case TokenKind::MinusMinus: {
            const core::Span span = mergeSpan(left->span, op.span);
            return makeExpr(span, UnaryExpr{
                .op = op.kind,
                .operand = std::move(left),
                .isPostfix = true
            });
        }
        case TokenKind::Less: {
            if (std::holds_alternative<IdentExpr>(left->node) ||
                std::holds_alternative<MemberExpr>(left->node) ||
                std::holds_alternative<UnifierExpr>(left->node)) {
                const uint32_t savedPos = current_;
                const bool savedPendingGreater = pendingGreater_;
                const size_t savedDiags = errors_.size();
                std::vector<TypeRef> gArgs;
                bool ok = true;
                do {
                    gArgs.push_back(parseTypeRef(true));
                    if (errors_.size() != savedDiags) { ok = false; break; }
                } while (match(TokenKind::Comma));
                if (ok && match(TokenKind::Greater) && errors_.size() == savedDiags) {
                    const TokenKind after = peek().kind;
                    if (after == TokenKind::LeftArrow || after == TokenKind::Semicolon ||
                        after == TokenKind::Dot || after == TokenKind::Comma ||
                        after == TokenKind::RParen || after == TokenKind::RBracket ||
                        after == TokenKind::RBrace || after == TokenKind::Assign ||
                        after == TokenKind::Caret) {
                        const core::Span endSpan = previous().span;
                        if (match(TokenKind::LeftArrow)) {
                            ExprPtr callExpr = parseFlowCall(std::move(left));
                            if (callExpr) {
                                if (auto* ce = std::get_if<CallExpr>(&callExpr->node)) {
                                    ce->genericArgs = std::move(gArgs);
                                } else if (auto* wrap = std::get_if<ExceptionalWrapExpr>(&callExpr->node)) {
                                    if (auto* innerCe = std::get_if<CallExpr>(&wrap->inner->node)) {
                                        innerCe->genericArgs = std::move(gArgs);
                                    }
                                }
                            }
                            return callExpr;
                        }
                        return makeExpr(mergeSpan(left->span, endSpan), CallExpr{
                            .callee = std::move(left),
                            .genericArgs = std::move(gArgs),
                            .args = {},
                            .isFlowCall = false
                        });
                    }
                }
                current_ = savedPos;
                pendingGreater_ = savedPendingGreater;
                errors_.resize(savedDiags);
            }
            break;
        }
        default:
            break;
    }

    const Precedence nextMinPrec = isRightAssociative(op.kind)
        ? prec
        : static_cast<Precedence>(static_cast<uint8_t>(prec) + 1);

    ExprPtr right = parseExpression(nextMinPrec);
    if (!right) return nullptr;

    const core::Span span = mergeSpan(left->span, right->span);
    return makeExpr(span, BinaryExpr{
        .left = std::move(left),
        .op = op.kind,
        .right = std::move(right)
    });
}

ExprPtr Parser::parseFlowCall(ExprPtr callee) {
    std::vector<CallArg> args;
    bool seenNamed = false;

    do {
        const core::Span argStart = peek().span;
        std::optional<std::string_view> argName;

        if (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Colon) {
            argName = advance().lexeme;
            advance();
            seenNamed = true;
        } else if (seenNamed) {
            reportError("Positional argument cannot follow a named argument", peek().span);
        }

        const bool prevFlowArg = inFlowCallArg_;
        inFlowCallArg_ = true;
        ExprPtr value = parseExpression(Precedence::FlowCall);
        inFlowCallArg_ = prevFlowArg;
        if (!value) return nullptr;

        const core::Span argSpan = mergeSpan(argStart, value->span);
        args.push_back(CallArg{
            .name = argName,
            .value = std::move(value),
            .span = argSpan
        });
    } while (match(TokenKind::Comma));

    bool terminatedByCascade = false;
    if (check(TokenKind::DotDot)) {
        const TokenKind after = peekNext().kind;
        if (after != TokenKind::Identifier && after != TokenKind::KwBit && after != TokenKind::KwSbit) {
            advance();
            terminatedByCascade = true;
        }
    }

    const core::Span span = mergeSpan(callee->span, terminatedByCascade ? previous().span : args.back().span);
    if (auto* wrap = std::get_if<ExceptionalWrapExpr>(&callee->node)) {
        ExprPtr innerCallee = std::move(wrap->inner);
        ExprPtr call = makeExpr(span, CallExpr{
            .callee = std::move(innerCallee),
            .args = std::move(args),
            .isFlowCall = true
        });
        return makeExpr(span, ExceptionalWrapExpr{.inner = std::move(call)});
    }
    return makeExpr(span, CallExpr{
        .callee = std::move(callee),
        .args = std::move(args),
        .isFlowCall = true
    });
}

ExprPtr Parser::parseCascade(ExprPtr target) {
    if (!match(TokenKind::KwBit) && !match(TokenKind::KwSbit) &&
        !expect(TokenKind::Identifier, "Expected member name after '..'")) {
        return nullptr;
    }
    const Token& memberTok = previous();

    std::optional<TokenKind> assignOp;
    ExprPtr assignRhs;
    bool hasFlowArgs = false;
    std::vector<CallArg> args;

    switch (peek().kind) {
        case TokenKind::Assign:
        case TokenKind::PlusEq:
        case TokenKind::MinusEq:
        case TokenKind::StarEq:
        case TokenKind::SlashEq:
        case TokenKind::PercentEq:
        case TokenKind::ShlEq:
        case TokenKind::ShrEq:
        case TokenKind::QuestionEq: {
            assignOp = advance().kind;
            assignRhs = parseExpression(Precedence::Ternary);
            if (!assignRhs) return nullptr;
            break;
        }
        default: {
            if (match(TokenKind::LeftArrow)) {
                hasFlowArgs = true;
                bool seenNamed = false;
                do {
                    const core::Span argStart = peek().span;
                    std::optional<std::string_view> argName;

                    if (check(TokenKind::Identifier) && peekNext().kind == TokenKind::Colon) {
                        argName = advance().lexeme;
                        advance();
                        seenNamed = true;
                    } else if (seenNamed) {
                        reportError("Positional argument cannot follow a named argument", peek().span);
                    }

                    ExprPtr value = parseExpression(Precedence::FlowCall);
                    if (!value) return nullptr;

                    const core::Span argSpan = mergeSpan(argStart, value->span);
                    args.push_back(CallArg{
                        .name = argName,
                        .value = std::move(value),
                        .span = argSpan
                    });
                } while (match(TokenKind::Comma));
            }
            break;
        }
    }

    const core::Span span = mergeSpan(target->span, previous().span);
    return makeExpr(span, CascadeExpr{
        .target = std::move(target),
        .member = memberTok.lexeme,
        .assignOp = assignOp,
        .assignRhs = std::move(assignRhs),
        .hasFlowArgs = hasFlowArgs,
        .args = std::move(args)
    });
}

ExprPtr Parser::parseIndex(ExprPtr object) {
    ExprPtr index = parseExpression(Precedence::None);
    if (!index) return nullptr;
    if (!expect(TokenKind::RBracket, "Expected ']' after index expression")) return nullptr;

    const core::Span span = mergeSpan(object->span, previous().span);
    return makeExpr(span, IndexExpr{
        .object = std::move(object),
        .index = std::move(index)
    });
}

ExprPtr Parser::parseMember(ExprPtr object, bool isNullSafe) {
    if (!match(TokenKind::KwBit) && !match(TokenKind::KwSbit) && !match(TokenKind::KwWait) &&
        !expect(TokenKind::Identifier, "Expected member name")) return nullptr;
    const Token& memberTok = previous();
    const core::Span span = mergeSpan(object->span, memberTok.span);
    return makeExpr(span, MemberExpr{
        .object = std::move(object),
        .member = memberTok.lexeme,
        .isNullSafe = isNullSafe
    });
}

ExprPtr Parser::parseArrayLiteral() {
    const core::Span startSpan = previous().span;
    std::vector<ExprPtr> elements;

    if (!check(TokenKind::RBracket)) {
        do {
            ExprPtr elem = parseExpression(Precedence::None);
            if (!elem) return nullptr;
            elements.push_back(std::move(elem));
        } while (match(TokenKind::Comma));
    }

    if (!expect(TokenKind::RBracket, "Expected ']' after array literal")) return nullptr;
    return makeExpr(mergeSpan(startSpan, previous().span), ArrayLiteralExpr{
        .elements = std::move(elements)
    });
}

std::vector<CallArg> Parser::parseFieldInitBlock() {
    std::vector<CallArg> inits;
    if (!expect(TokenKind::LBrace, "Expected '{' to start field initializer block")) return inits;
    while (!check(TokenKind::RBrace) && !isAtEnd()) {
        const Token& fieldTok = peek();
        if (!expect(TokenKind::Identifier, "Expected field name in initializer block")) break;
        if (!expect(TokenKind::Assign, "Expected '=' after field name in initializer block")) break;
        ExprPtr val = parseExpression(Precedence::None);
        if (!val) break;
        const core::Span sp = mergeSpan(fieldTok.span, val->span);
        CallArg arg;
        arg.span = sp;
        arg.name = fieldTok.lexeme;
        arg.value = std::move(val);
        inits.push_back(std::move(arg));
        if (!match(TokenKind::Comma) && !match(TokenKind::Semicolon)) {
            if (!check(TokenKind::RBrace)) {
                reportError("Expected ',' or '}' after field initializer", peek().span);
                break;
            }
        }
    }
    expect(TokenKind::RBrace, "Expected '}' after field initializer block");
    return inits;
}

ExprPtr Parser::parseBuiltinOp(const Token& nameTok) {
    expect(TokenKind::LParen, "Expected '(' after built-in operator");
    std::string_view target;
    std::optional<TypeRef> targetType;
    ExprPtr argExpr;
    if (!check(TokenKind::RParen) && !isAtEnd()) {
        if (nameTok.lexeme == "classOf") {
            const uint32_t savedPos = current_;
            const size_t savedErrCount = errors_.size();
            TypeRef tr = parseTypeRef(true);
            if (errors_.size() == savedErrCount && check(TokenKind::RParen)) {
                target = tr.name;
                targetType = std::move(tr);
            } else {
                current_ = savedPos;
                errors_.resize(savedErrCount);
                argExpr = parseExpression();
            }
        } else if (nameTok.lexeme == "sizeOf") {
            TypeRef tr = parseTypeRef(true);
            target = tr.name;
            targetType = std::move(tr);
        } else {
            target = advance().lexeme;
        }
    } else {
        reportError("Expected argument inside '" + std::string(nameTok.lexeme) + "(...)'", peek().span);
    }
    expect(TokenKind::RParen, "Expected ')' after built-in operator argument");
    return makeExpr(mergeSpan(nameTok.span, previous().span), BuiltinOpExpr{
        .opName = nameTok.lexeme,
        .target = target,
        .targetType = std::move(targetType),
        .argExpr = std::move(argExpr)
    });
}

}