#pragma once

#include "kinet/core/Span.h"

#include <cstdint>
#include <string_view>

namespace kinet::frontend {

enum class TokenKind : uint16_t {
    Eof = 0,
    Invalid,

    // Литералы и идентификаторы
    Identifier,
    IntLiteral,
    FloatLiteral,
    StringLiteral,

    // Ключевые слова структуры и модулей
    KwNamespace,
    KwImport,
    KwClass,
    KwFrame,
    KwContract,
    KwLambdaContract, // lambda-contract
    KwTemplate,
    KwEnum,
    KwMark,           // mark
    KwMarkProcessor,  // mark-processor
    KwProps,
    KwSealed,
    KwEmbody,
    KwField,
    KwChain,
    KwOperator,
    KwConstructor,
    KwDestructor,
    KwConstruct,
    KwParent,
    KwExtend,
    KwThis,

    // Модификаторы и память
    KwLock,
    KwLink,
    KwCopy,
    KwSafe,
    KwManual,
    KwScoped,
    KwProvided,
    KwProvide,
    KwArena,
    KwArgument,       // argument / -arg
    KwClassManage,    // class-manage
    KwOverride,
    KwAsync,
    KwWait,
    KwLazy,
    KwDelete,
    KwFun,

    // Поток управления
    KwRequire,
    KwEnsure,
    KwDefer,
    KwWhen,
    KwThat,
    KwIf,
    KwElseIf,         // else-if
    KwElse,
    KwAfter,
    KwWhile,
    KwDo,
    KwFor,
    KwForReverse,     // for-reverse
    KwIn,
    KwStep,
    KwTry,
    KwReturn,
    KwBreak,
    KwProceed,
    KwLoop,

    // Выражения и примитивные типы
    KwNew,
    KwTrue,
    KwFalse,
    KwNull,
    KwAny,
    KwAs,
    KwInt,
    KwLong,
    KwShort,
    KwByte,
    KwUint,
    KwUlong,
    KwUshort,
    KwUbyte,
    KwFloat,
    KwDouble,
    KwBool,
    KwBit,
    KwSbit,
    KwNone,

    // Разделители и операторы
    LParen,
    RParen,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    Comma,
    Semicolon,
    Colon,
    Dot,
    DotDot,           // ..
    DotDotLess,       // ..<
    Hash,
    At,
    Question,
    QuestionQuestion, // ??
    Bang,
    Tilde,
    Caret,
    LeftArrow,        // <-
    FatArrow,         // =>
    Assign,
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    Power,            // **
    PlusPlus,
    MinusMinus,
    PlusEq,
    MinusEq,
    StarEq,
    SlashEq,
    PercentEq,
    ShlEq,
    ShrEq,
    QuestionEq,
    EqEq,
    BangEq,
    Less,
    LessEq,
    Greater,
    GreaterEq,
    AndAnd,
    OrOr,
    Pipe,
    Amp,
    Shl,
    Shr
};

struct Token {
    TokenKind kind = TokenKind::Eof;
    std::string_view lexeme{};
    core::Span span{};
};

} // namespace kinet::frontend