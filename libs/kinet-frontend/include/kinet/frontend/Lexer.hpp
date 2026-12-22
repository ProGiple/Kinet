#pragma once

#include "kinet/core/Span.h"
#include "kinet/frontend/Token.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::frontend {

    struct LexError {
        std::string message;
        core::Span span;
    };

    struct LexResult {
        std::vector<Token> tokens;
        std::vector<LexError> errors;
    };

    class Lexer {
    public:
        explicit Lexer(std::string_view source, uint16_t fileId = 0) noexcept;
        LexResult tokenize();
        static const std::vector<std::pair<std::string_view, TokenKind>>& allKeywords() noexcept;

    private:
        bool isAtEnd() const noexcept;
        char peek() const noexcept;
        char peekAt(uint32_t offset) const noexcept;
        char advance() noexcept;
        bool match(char expected) noexcept;

        void skipWhitespaceAndComments();
        Token scanString();
        Token scanMultilineString();
        Token scanNumber();
        Token scanIdentifierOrKeyword();

        core::Span makeSpan(uint32_t startOffset, uint32_t startLine, uint32_t startCol) const noexcept;
        void reportError(std::string message, core::Span span);

        static bool isIdentStart(char c) noexcept;
        static bool isIdentContinue(char c) noexcept;
        static TokenKind lookupKeyword(std::string_view word) noexcept;

        std::string_view source_;
        uint16_t fileId_ = 0;
        uint32_t pos_ = 0;
        uint32_t line_ = 1;
        uint32_t col_ = 1;
        std::vector<LexError> errors_;
    };

}