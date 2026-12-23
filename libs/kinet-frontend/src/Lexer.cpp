#include "kinet/frontend/Lexer.hpp"

#include <cctype>
#include <unordered_map>

namespace kinet::frontend {

Lexer::Lexer(std::string_view source, uint16_t fileId) noexcept : source_(source), fileId_(fileId) {}

bool Lexer::isAtEnd() const noexcept {
    return pos_ >= source_.size();
}

char Lexer::peek() const noexcept {
    return isAtEnd() ? '\0' : source_[pos_];
}

char Lexer::peekAt(uint32_t offset) const noexcept {
    const uint32_t idx = pos_ + offset;
    return (idx < source_.size()) ? source_[idx] : '\0';
}

char Lexer::advance() noexcept {
    if (isAtEnd()) {
        return '\0';
    }
    const char c = source_[pos_++];
    if (c == '\n') {
        ++line_;
        col_ = 1;
    } else {
        ++col_;
    }
    return c;
}

bool Lexer::match(char expected) noexcept {
    if (isAtEnd() || source_[pos_] != expected) {
        return false;
    }
    advance();
    return true;
}

core::Span Lexer::makeSpan(uint32_t startOffset, uint32_t startLine, uint32_t startCol) const noexcept {
    return core::Span{
        .offset = startOffset,
        .length = pos_ - startOffset,
        .line = startLine,
        .column = startCol,
        .fileId = fileId_
    };
}

void Lexer::reportError(std::string message, core::Span span) {
    errors_.push_back(LexError{
        .message = std::move(message),
        .span = span
    });
}

bool Lexer::isIdentStart(char c) noexcept {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalpha(uc) != 0 || c == '_';
}

bool Lexer::isIdentContinue(char c) noexcept {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_';
}

const std::vector<std::pair<std::string_view, TokenKind>>& Lexer::allKeywords() noexcept {
    static const std::vector<std::pair<std::string_view, TokenKind>> kList = {
        {"namespace",       TokenKind::KwNamespace},
        {"import",          TokenKind::KwImport},
        {"class",           TokenKind::KwClass},
        {"frame",           TokenKind::KwFrame},
        {"contract",        TokenKind::KwContract},
        {"lambda-contract", TokenKind::KwLambdaContract},
        {"template",        TokenKind::KwTemplate},
        {"enum",            TokenKind::KwEnum},
        {"mark",            TokenKind::KwMark},
        {"mark-processor",  TokenKind::KwMarkProcessor},
        {"props",           TokenKind::KwProps},
        {"sealed",          TokenKind::KwSealed},
        {"embody",          TokenKind::KwEmbody},
        {"field",           TokenKind::KwField},
        {"chain",           TokenKind::KwChain},
        {"operator",        TokenKind::KwOperator},
        {"constructor",     TokenKind::KwConstructor},
        {"destructor",      TokenKind::KwDestructor},
        {"construct",       TokenKind::KwConstruct},
        {"parent",          TokenKind::KwParent},
        {"extend",          TokenKind::KwExtend},
        {"this",            TokenKind::KwThis},
        {"lock",            TokenKind::KwLock},
        {"link",            TokenKind::KwLink},
        {"copy",            TokenKind::KwCopy},
        {"safe",            TokenKind::KwSafe},
        {"manual",          TokenKind::KwManual},
        {"scoped",          TokenKind::KwScoped},
        {"provided",        TokenKind::KwProvided},
        {"provide",         TokenKind::KwProvide},
        {"arena",           TokenKind::KwArena},
        {"argument",        TokenKind::KwArgument},
        {"class-manage",    TokenKind::KwClassManage},
        {"override",        TokenKind::KwOverride},
        {"async",           TokenKind::KwAsync},
        {"wait",            TokenKind::KwWait},
        {"lazy",            TokenKind::KwLazy},
        {"delete",          TokenKind::KwDelete},
        {"fun",             TokenKind::KwFun},
        {"require",         TokenKind::KwRequire},
        {"ensure",          TokenKind::KwEnsure},
        {"defer",           TokenKind::KwDefer},
        {"when",            TokenKind::KwWhen},
        {"that",            TokenKind::KwThat},
        {"if",              TokenKind::KwIf},
        {"else-if",         TokenKind::KwElseIf},
        {"else",            TokenKind::KwElse},
        {"after",           TokenKind::KwAfter},
        {"while",           TokenKind::KwWhile},
        {"do",              TokenKind::KwDo},
        {"for",             TokenKind::KwFor},
        {"for-reverse",     TokenKind::KwForReverse},
        {"in",              TokenKind::KwIn},
        {"step",            TokenKind::KwStep},
        {"try",             TokenKind::KwTry},
        {"return",          TokenKind::KwReturn},
        {"break",           TokenKind::KwBreak},
        {"proceed",         TokenKind::KwProceed},
        {"loop",            TokenKind::KwLoop},
        {"new",             TokenKind::KwNew},
        {"true",            TokenKind::KwTrue},
        {"false",           TokenKind::KwFalse},
        {"null",            TokenKind::KwNull},
        {"any",             TokenKind::KwAny},
        {"as",              TokenKind::KwAs},
        {"int",             TokenKind::KwInt},
        {"long",            TokenKind::KwLong},
        {"short",           TokenKind::KwShort},
        {"byte",            TokenKind::KwByte},
        {"uint",            TokenKind::KwUint},
        {"ulong",           TokenKind::KwUlong},
        {"ushort",          TokenKind::KwUshort},
        {"ubyte",           TokenKind::KwUbyte},
        {"float",           TokenKind::KwFloat},
        {"double",          TokenKind::KwDouble},
        {"bool",            TokenKind::KwBool},
        {"bit",             TokenKind::KwBit},
        {"sbit",            TokenKind::KwSbit},
        {"none",            TokenKind::KwNone}
    };
    return kList;
}

TokenKind Lexer::lookupKeyword(std::string_view word) noexcept {
    static const std::unordered_map<std::string_view, TokenKind> kKeywords = [] {
        std::unordered_map<std::string_view, TokenKind> m;
        for (const auto& [k, v] : allKeywords()) m.emplace(k, v);
        return m;
    }();

    if (auto it = kKeywords.find(word); it != kKeywords.end()) {
        return it->second;
    }
    return TokenKind::Identifier;
}

void Lexer::skipWhitespaceAndComments() {
    while (!isAtEnd()) {
        const char c = peek();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            advance();
            continue;
        }
        if (c == '/' && peekAt(1) == '/') {
            while (!isAtEnd() && peek() != '\n') {
                advance();
            }
            continue;
        }
        if (c == '/' && peekAt(1) == '*') {
            const uint32_t startOff = pos_;
            const uint32_t startLine = line_;
            const uint32_t startCol = col_;
            advance();
            advance();
            bool closed = false;
            while (!isAtEnd()) {
                if (peek() == '*' && peekAt(1) == '/') {
                    advance();
                    advance();
                    closed = true;
                    break;
                }
                advance();
            }
            if (!closed) {
                reportError("Unterminated block comment", makeSpan(startOff, startLine, startCol));
            }
            continue;
        }
        break;
    }
}

Token Lexer::scanMultilineString() {
    const uint32_t startOff = pos_;
    const uint32_t startLine = line_;
    const uint32_t startCol = col_;
    advance();
    advance();
    advance();

    bool closed = false;
    while (!isAtEnd()) {
        if (peek() == '\\') {
            advance();
            if (!isAtEnd()) advance();
            continue;
        }
        if (peek() == '"' && peekAt(1) == '"' && peekAt(2) == '"') {
            advance();
            advance();
            advance();
            closed = true;
            break;
        }
        advance();
    }

    const core::Span span = makeSpan(startOff, startLine, startCol);
    if (!closed) {
        reportError("Unterminated multiline string literal", span);
    }
    return Token{
        .kind = TokenKind::StringLiteral,
        .lexeme = source_.substr(startOff, pos_ - startOff),
        .span = span
    };
}

Token Lexer::scanString() {
    const uint32_t startOff = pos_;
    const uint32_t startLine = line_;
    const uint32_t startCol = col_;
    advance();

    bool closed = false;
    uint32_t interpDepth = 0;
    while (!isAtEnd()) {
        const char c = peek();
        if (c == '\\') {
            advance();
            if (!isAtEnd()) {
                advance();
            }
            continue;
        }
        if (c == '$' && peekAt(1) == '[') {
            advance();
            advance();
            ++interpDepth;
            continue;
        }
        if (interpDepth > 0) {
            if (c == '[') {
                ++interpDepth;
                advance();
                continue;
            }
            if (c == ']') {
                --interpDepth;
                advance();
                continue;
            }
            if (c == '"') {
                advance();
                while (!isAtEnd()) {
                    const char ic = peek();
                    if (ic == '\\') {
                        advance();
                        if (!isAtEnd()) advance();
                        continue;
                    }
                    if (ic == '"') {
                        advance();
                        break;
                    }
                    if (ic == '\n') break;
                    advance();
                }
                continue;
            }
            advance();
            continue;
        }
        if (c == '"') {
            advance();
            closed = true;
            break;
        }
        if (c == '\n') {
            break;
        }
        advance();
    }

    const core::Span span = makeSpan(startOff, startLine, startCol);
    if (!closed) {
        reportError("Unterminated string literal", span);
    }
    return Token{
        .kind = TokenKind::StringLiteral,
        .lexeme = source_.substr(startOff, pos_ - startOff),
        .span = span
    };
}

Token Lexer::scanNumber() {
    const uint32_t startOff = pos_;
    const uint32_t startLine = line_;
    const uint32_t startCol = col_;
    bool isFloat = false;

    if (peek() == '0' && (peekAt(1) == 'x' || peekAt(1) == 'X')) {
        advance();
        advance();
        while (!isAtEnd() && (std::isxdigit(static_cast<unsigned char>(peek())) != 0 || peek() == '_')) {
            advance();
        }
    } else if (peek() == '0' && (peekAt(1) == 'b' || peekAt(1) == 'B')) {
        advance();
        advance();
        while (!isAtEnd() && (peek() == '0' || peek() == '1' || peek() == '_')) {
            advance();
        }
    } else {
        while (!isAtEnd() && (std::isdigit(static_cast<unsigned char>(peek())) != 0 || peek() == '_')) {
            advance();
        }
        if (peek() == '.' && std::isdigit(static_cast<unsigned char>(peekAt(1))) != 0) {
            isFloat = true;
            advance();
            while (!isAtEnd() && (std::isdigit(static_cast<unsigned char>(peek())) != 0 || peek() == '_')) {
                advance();
            }
        }
        if ((peek() == 'e' || peek() == 'E')) {
            const char next = peekAt(1);
            const bool hasSign = (next == '+' || next == '-') && std::isdigit(static_cast<unsigned char>(peekAt(2))) != 0;
            const bool hasDigit = std::isdigit(static_cast<unsigned char>(next)) != 0;
            if (hasSign || hasDigit) {
                isFloat = true;
                advance();
                if (peek() == '+' || peek() == '-') advance();
                while (!isAtEnd() && (std::isdigit(static_cast<unsigned char>(peek())) != 0 || peek() == '_')) {
                    advance();
                }
            }
        }
    }

    if (peek() == 'f' || peek() == 'F') {
        isFloat = true;
        advance();
    } else if (!isFloat) {
        if (peek() == 'u' || peek() == 'U') {
            advance();
            if (peek() == 'l' || peek() == 'L') {
                advance();
            }
        } else if (peek() == 'l' || peek() == 'L') {
            advance();
        }
    }

    return Token{
        .kind = isFloat ? TokenKind::FloatLiteral : TokenKind::IntLiteral,
        .lexeme = source_.substr(startOff, pos_ - startOff),
        .span = makeSpan(startOff, startLine, startCol)
    };
}

Token Lexer::scanIdentifierOrKeyword() {
    const uint32_t startOff = pos_;
    const uint32_t startLine = line_;
    const uint32_t startCol = col_;

    while (!isAtEnd() && isIdentContinue(peek())) {
        advance();
    }

    if (peek() == '-' && isIdentStart(peekAt(1))) {
        uint32_t look = pos_ + 1;
        while (look < source_.size() && isIdentContinue(source_[look])) {
            ++look;
        }
        const std::string_view candidate = source_.substr(startOff, look - startOff);
        const TokenKind hyphKind = lookupKeyword(candidate);
        if (hyphKind != TokenKind::Identifier) {
            while (pos_ < look) {
                advance();
            }
            return Token{
                .kind = hyphKind,
                .lexeme = candidate,
                .span = makeSpan(startOff, startLine, startCol)
            };
        }
    }

    const std::string_view word = source_.substr(startOff, pos_ - startOff);
    return Token{
        .kind = lookupKeyword(word),
        .lexeme = word,
        .span = makeSpan(startOff, startLine, startCol)
    };
}

LexResult Lexer::tokenize() {
    LexResult res;
    errors_.clear();

    while (true) {
        skipWhitespaceAndComments();
        if (isAtEnd()) {
            res.tokens.push_back(Token{
                .kind = TokenKind::Eof,
                .lexeme = {},
                .span = core::Span{.offset = pos_, .length = 0, .line = line_, .column = col_}
            });
            break;
        }

        const uint32_t startOff = pos_;
        const uint32_t startLine = line_;
        const uint32_t startCol = col_;
        const char c = peek();

        if (c == '"') {
            res.tokens.push_back((peekAt(1) == '"' && peekAt(2) == '"') ? scanMultilineString() : scanString());
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
            res.tokens.push_back(scanNumber());
            continue;
        }
        if (isIdentStart(c)) {
            res.tokens.push_back(scanIdentifierOrKeyword());
            continue;
        }

        const bool prevWasIdent = (pos_ > 0 && isIdentContinue(source_[pos_ - 1]));
        if (!prevWasIdent && c == '-' &&
            peekAt(1) == 'a' && peekAt(2) == 'r' && peekAt(3) == 'g' &&
            !isIdentContinue(peekAt(4))) {
            advance();
            advance();
            advance();
            advance();
            res.tokens.push_back(Token{
                .kind = TokenKind::KwArgument,
                .lexeme = source_.substr(startOff, pos_ - startOff),
                .span = makeSpan(startOff, startLine, startCol)
            });
            continue;
        }

        advance();
        TokenKind kind = TokenKind::Invalid;
        switch (c) {
            case '(': kind = TokenKind::LParen; break;
            case ')': kind = TokenKind::RParen; break;
            case '{': kind = TokenKind::LBrace; break;
            case '}': kind = TokenKind::RBrace; break;
            case '[': kind = TokenKind::LBracket; break;
            case ']': kind = TokenKind::RBracket; break;
            case ',': kind = TokenKind::Comma; break;
            case ';': kind = TokenKind::Semicolon; break;
            case ':': kind = TokenKind::Colon; break;
            case '#': kind = match('!') ? TokenKind::HashBang : TokenKind::Hash; break;
            case '@': kind = TokenKind::At; break;
            case '~': kind = TokenKind::Tilde; break;
            case '^': kind = TokenKind::Caret; break;
            case '.':
                if (match('.')) {
                    if (match('.'))      kind = TokenKind::DotDotDot;
                    else if (match('<')) kind = TokenKind::DotDotLess;
                    else                 kind = TokenKind::DotDot;
                } else {
                    kind = TokenKind::Dot;
                }
                break;
            case '?':
                if (match('='))      kind = TokenKind::QuestionEq;
                else if (match('?')) kind = TokenKind::QuestionQuestion;
                else                 kind = TokenKind::Question;
                break;
            case '!': kind = match('=') ? TokenKind::BangEq : TokenKind::Bang; break;
            case '=':
                if (match('='))      kind = TokenKind::EqEq;
                else if (match('>')) kind = TokenKind::FatArrow;
                else                 kind = TokenKind::Assign;
                break;
            case '+':
                if (match('+'))      kind = TokenKind::PlusPlus;
                else if (match('=')) kind = TokenKind::PlusEq;
                else                 kind = TokenKind::Plus;
                break;
            case '-':
                if (match('-'))      kind = TokenKind::MinusMinus;
                else if (match('=')) kind = TokenKind::MinusEq;
                else                 kind = TokenKind::Minus;
                break;
            case '*':
                if (match('*'))      kind = TokenKind::Power;
                else if (match('=')) kind = TokenKind::StarEq;
                else                 kind = TokenKind::Star;
                break;
            case '/': kind = match('=') ? TokenKind::SlashEq : TokenKind::Slash; break;
            case '%': kind = match('=') ? TokenKind::PercentEq : TokenKind::Percent; break;
            case '<':
                if (match('-'))      kind = TokenKind::LeftArrow;
                else if (match('=')) kind = TokenKind::LessEq;
                else if (match('<')) kind = match('=') ? TokenKind::ShlEq : TokenKind::Shl;
                else                 kind = TokenKind::Less;
                break;
            case '>':
                if (match('='))      kind = TokenKind::GreaterEq;
                else if (match('>')) kind = match('=') ? TokenKind::ShrEq : TokenKind::Shr;
                else                 kind = TokenKind::Greater;
                break;
            case '&': kind = match('&') ? TokenKind::AndAnd : TokenKind::Amp; break;
            case '|': kind = match('|') ? TokenKind::OrOr : TokenKind::Pipe; break;
            default:
                reportError(std::string("Unexpected character '") + c + "'",
                            makeSpan(startOff, startLine, startCol));
                break;
        }

        res.tokens.push_back(Token{
            .kind = kind,
            .lexeme = source_.substr(startOff, pos_ - startOff),
            .span = makeSpan(startOff, startLine, startCol)
        });
    }

    res.errors = std::move(errors_);
    return res;
}

}