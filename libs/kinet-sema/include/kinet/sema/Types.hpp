#pragma once

#include "kinet/core/Span.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kinet::frontend {
struct ClassDecl;
}

namespace kinet::sema {

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
    size_t operator()(const std::string& s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
    size_t operator()(const char* s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
};

using TypeID = uint32_t;

inline constexpr TypeID kErrorType        = 0;
inline constexpr TypeID kNoneType         = 1;
inline constexpr TypeID kIntType          = 2;
inline constexpr TypeID kLongType         = 3;
inline constexpr TypeID kShortType        = 4;
inline constexpr TypeID kByteType         = 5;
inline constexpr TypeID kUintType         = 6;
inline constexpr TypeID kUlongType        = 7;
inline constexpr TypeID kUshortType       = 8;
inline constexpr TypeID kUbyteType        = 9;
inline constexpr TypeID kFloatType        = 10;
inline constexpr TypeID kDoubleType       = 11;
inline constexpr TypeID kBoolType         = 12;
inline constexpr TypeID kStringType       = 13;
inline constexpr TypeID kAnyType          = 14;
inline constexpr TypeID kNullType         = 15;
inline constexpr TypeID kUntypedIntType   = 16;
inline constexpr TypeID kUntypedFloatType = 17;
inline constexpr TypeID kLoopResultType   = 18;
inline constexpr TypeID kEmptyArrayType   = 19;
inline constexpr TypeID kSelfType         = 20;

enum class TypeKind : uint8_t {
    Error,
    Primitive,
    BitInt,
    Class,
    Frame,
    Contract,
    Template,
    Enum,
    Mark,
    MarkProcessor,
    Tuple,
    Array,
    Nullable,
    NonNull,
    Exceptional,
    Exact,
    Intersection,
    Union,
    Phased,
    Lazy,
    Channel,
    Shared,
    Incoming,
    RawPointer,
    GenericParam,
    Self
};

enum class MemoryColor : uint8_t {
    Value,
    Safe,
    Scoped,
    Manual,
    Arena,
    BorrowLink
};

struct TypeInfo {
    TypeID id = kErrorType;
    TypeKind kind = TypeKind::Error;
    std::string name{};
    TypeID inner = kErrorType;
    std::vector<TypeID> elements{};
    const frontend::ClassDecl* decl = nullptr;
    uint8_t bitWidth = 0;
    bool isSigned = false;
    uint32_t phaseMask = 0;
};

class TypeRegistry {
public:
    TypeRegistry() {
        registerBuiltin(kErrorType,        TypeKind::Error,     "<error>");
        registerBuiltin(kNoneType,         TypeKind::Primitive, "none");
        registerBuiltin(kIntType,          TypeKind::Primitive, "int");
        registerBuiltin(kLongType,         TypeKind::Primitive, "long");
        registerBuiltin(kShortType,        TypeKind::Primitive, "short");
        registerBuiltin(kByteType,         TypeKind::Primitive, "byte");
        registerBuiltin(kUintType,         TypeKind::Primitive, "uint");
        registerBuiltin(kUlongType,        TypeKind::Primitive, "ulong");
        registerBuiltin(kUshortType,       TypeKind::Primitive, "ushort");
        registerBuiltin(kUbyteType,        TypeKind::Primitive, "ubyte");
        registerBuiltin(kFloatType,        TypeKind::Primitive, "float");
        registerBuiltin(kDoubleType,       TypeKind::Primitive, "double");
        registerBuiltin(kBoolType,         TypeKind::Primitive, "bool");
        registerBuiltin(kStringType,       TypeKind::Frame,     "string");
        registerBuiltin(kAnyType,          TypeKind::Primitive, "any");
        registerBuiltin(kNullType,         TypeKind::Primitive, "null");
        registerBuiltin(kUntypedIntType,   TypeKind::Primitive, "<untyped int>");
        registerBuiltin(kUntypedFloatType, TypeKind::Primitive, "<untyped float>");
        registerBuiltin(kLoopResultType,   TypeKind::Primitive, "<loop result>");
        registerBuiltin(kEmptyArrayType,   TypeKind::Array,     "[]");
        registerBuiltin(kSelfType,         TypeKind::Self,      "this");
    }

    TypeID registerNominal(std::string_view displayName,
                           TypeKind kind,
                           const frontend::ClassDecl* decl,
                           std::string_view fqn = {}) {
        const std::string key = fqn.empty() ? std::string(displayName) : std::string(fqn);
        if (auto it = byFqn_.find(key); it != byFqn_.end()) {
            return it->second;
        }
        const TypeID id = static_cast<TypeID>(types_.size());
        types_.push_back(TypeInfo{
            .id = id,
            .kind = kind,
            .name = std::string(displayName),
            .inner = kErrorType,
            .elements = {},
            .decl = decl
        });
        byFqn_.emplace(key, id);
        if (!byName_.contains(types_.back().name)) {
            byName_.emplace(types_.back().name, id);
        }
        return id;
    }

    std::optional<TypeID> lookupByName(std::string_view name) const noexcept {
        if (auto it = byName_.find(name); it != byName_.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    std::optional<TypeID> lookupByFqn(std::string_view fqn) const noexcept {
        if (auto it = byFqn_.find(fqn); it != byFqn_.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    TypeID getOrCreateGenericParam(std::string_view name) {
        std::string key(name);
        if (auto it = genericParamCache_.find(key); it != genericParamCache_.end()) return it->second;
        const auto id = static_cast<TypeID>(types_.size());
        types_.push_back(TypeInfo{
            .id = id,
            .kind = TypeKind::GenericParam,
            .name = key
        });
        genericParamCache_.emplace(std::move(key), id);
        return id;
    }

    TypeID getOrCreateBitInt(uint8_t width, bool isSigned) {
        const uint16_t key = static_cast<uint16_t>((isSigned ? 0x100u : 0u) | width);
        if (auto it = bitIntCache_.find(key); it != bitIntCache_.end()) {
            return it->second;
        }
        const TypeID id = static_cast<TypeID>(types_.size());
        std::string name = (isSigned ? "sbit[" : "bit[") + std::to_string(width) + "]";
        types_.push_back(TypeInfo{
            .id = id,
            .kind = TypeKind::BitInt,
            .name = std::move(name),
            .inner = kErrorType,
            .elements = {},
            .decl = nullptr,
            .bitWidth = width,
            .isSigned = isSigned
        });
        bitIntCache_.emplace(key, id);
        return id;
    }

    TypeID getOrCreatePhased(TypeID baseClass, uint32_t phaseMask, std::string phaseDisplay) {
        if (baseClass == kErrorType || phaseMask == 0) return baseClass;
        const uint64_t key = (static_cast<uint64_t>(baseClass) << 32) | static_cast<uint64_t>(phaseMask);
        if (auto it = phasedCache_.find(key); it != phasedCache_.end()) return it->second;
        const TypeID id = static_cast<TypeID>(types_.size());
        std::string name = get(baseClass).name + "@" + phaseDisplay;
        types_.push_back(TypeInfo{
            .id = id, .kind = TypeKind::Phased, .name = std::move(name),
            .inner = baseClass, .elements = {}, .decl = get(baseClass).decl,
            .bitWidth = 0, .isSigned = false, .phaseMask = phaseMask
        });
        phasedCache_.emplace(key, id);
        return id;
    }

    TypeID getOrCreateUnion(std::vector<TypeID> elems) {
        std::vector<TypeID> flat;
        for (const TypeID e : elems) {
            if (e == kErrorType) continue;
            const TypeInfo& info = get(e);
            if (info.kind == TypeKind::Union) {
                for (const TypeID sub : info.elements) {
                    if (std::find(flat.begin(), flat.end(), sub) == flat.end()) {
                        flat.push_back(sub);
                    }
                }
            } else if (std::find(flat.begin(), flat.end(), e) == flat.end()) {
                flat.push_back(e);
            }
        }
        if (flat.empty()) return kErrorType;
        if (flat.size() == 1) return flat[0];
        std::sort(flat.begin(), flat.end());
        return internComposite(TypeKind::Union, std::move(flat), "", " || ", "", unionCache_);
    }

    TypeID getOrCreateArray(TypeID elem) {
        return internWrapper(TypeKind::Array, elem, "[]", arrayCache_);
    }

    TypeID getOrCreateNullable(TypeID inner) {
        if (inner == kErrorType || get(inner).kind == TypeKind::Nullable) {
            return inner;
        }
        if (get(inner).kind == TypeKind::NonNull) {
            inner = get(inner).inner;
        }
        return internWrapper(TypeKind::Nullable, inner, "?", nullableCache_);
    }

    TypeID getOrCreateNonNull(TypeID inner) {
        return internWrapper(TypeKind::NonNull, inner, "!", nonNullCache_);
    }

    TypeID getOrCreateLazy(TypeID inner) {
        if (inner == kErrorType || get(inner).kind == TypeKind::Lazy) return inner;
        return internWrapper(TypeKind::Lazy, inner, "", lazyCache_);
    }

    TypeID getOrCreateChannel(TypeID inner) {
        return internGeneric1(TypeKind::Channel, inner, "Channel", channelCache_);
    }

    TypeID getOrCreateShared(TypeID inner) {
        return internGeneric1(TypeKind::Shared, inner, "Shared", sharedCache_);
    }

    TypeID getOrCreateIncoming(TypeID inner) {
        return internGeneric1(TypeKind::Incoming, inner, "Incoming", incomingCache_);
    }

    TypeID getOrCreateRawPointer(TypeID inner) {
        return internGeneric1(TypeKind::RawPointer, inner, "RawPointer", rawPointerCache_);
    }

    TypeID getOrCreateExceptional(TypeID inner) {
        if (inner == kErrorType || get(inner).kind == TypeKind::Exceptional) {
            return inner;
        }
        return internWrapper(TypeKind::Exceptional, inner, "~", exceptionalCache_);
    }

    TypeID getOrCreateExact(TypeID inner) {
        if (inner == kErrorType || get(inner).kind == TypeKind::Exact) {
            return inner;
        }
        if (auto it = exactCache_.find(inner); it != exactCache_.end()) {
            return it->second;
        }
        const TypeID id = static_cast<TypeID>(types_.size());
        std::string name = "lock " + get(inner).name;
        types_.push_back(TypeInfo{
            .id = id,
            .kind = TypeKind::Exact,
            .name = std::move(name),
            .inner = inner,
            .elements = {},
            .decl = nullptr
        });
        exactCache_.emplace(inner, id);
        return id;
    }

    TypeID getOrCreateTuple(std::vector<TypeID> elems) {
        return internComposite(TypeKind::Tuple, std::move(elems), "(", ", ", ")", tupleCache_);
    }

    TypeID getOrCreateIntersection(TypeID a, TypeID b) {
        if (a == kErrorType) return b;
        if (b == kErrorType) return a;
        if (a == b) return a;

        std::vector<TypeID> parts;
        auto append = [&](TypeID t) {
            const TypeInfo& info = get(t);
            if (info.kind == TypeKind::Intersection) {
                for (const TypeID e : info.elements) {
                    if (std::find(parts.begin(), parts.end(), e) == parts.end()) {
                        parts.push_back(e);
                    }
                }
            } else if (std::find(parts.begin(), parts.end(), t) == parts.end()) {
                parts.push_back(t);
            }
        };
        append(a);
        append(b);
        if (parts.size() == 1) {
            return parts[0];
        }
        return internComposite(TypeKind::Intersection, std::move(parts), "", " & ", "", intersectionCache_);
    }

    const TypeInfo& get(TypeID id) const noexcept {
        return (id < types_.size()) ? types_[id] : types_[kErrorType];
    }

    bool isInteger(TypeID id) const noexcept {
        return id == kIntType || id == kLongType || id == kShortType || id == kByteType ||
               id == kUintType || id == kUlongType || id == kUshortType || id == kUbyteType ||
               id == kUntypedIntType || get(id).kind == TypeKind::BitInt;
    }

    bool isFloat(TypeID id) const noexcept {
        return id == kFloatType || id == kDoubleType || id == kUntypedFloatType;
    }

    bool isNumeric(TypeID id) const noexcept {
        return isInteger(id) || isFloat(id);
    }

    bool isValueType(TypeID id) const noexcept {
        const TypeInfo& ti = get(id);
        if (ti.kind == TypeKind::NonNull || ti.kind == TypeKind::Exact) {
            return isValueType(ti.inner);
        }
        const TypeKind k = ti.kind;
        return k == TypeKind::Primitive || k == TypeKind::BitInt ||
               k == TypeKind::Frame || k == TypeKind::Tuple ||
               k == TypeKind::Enum || k == TypeKind::Exceptional ||
               k == TypeKind::Union || k == TypeKind::Lazy ||
               k == TypeKind::RawPointer;
    }

    TypeID unwrapExact(TypeID id) const noexcept {
        while (true) {
            const TypeInfo& info = get(id);
            if (info.kind == TypeKind::Exact || info.kind == TypeKind::Phased) id = info.inner;
            else return id;
        }
    }

    TypeID materialize(TypeID id) {
        if (id == kUntypedIntType)   return kIntType;
        if (id == kUntypedFloatType) return kDoubleType;
        if (id == kLoopResultType)   return kBoolType;

        const TypeInfo& info = get(id);
        if (info.kind == TypeKind::Tuple) {
            std::vector<TypeID> concrete;
            concrete.reserve(info.elements.size());
            bool changed = false;
            for (const TypeID e : info.elements) {
                const TypeID m = materialize(e);
                changed |= (m != e);
                concrete.push_back(m);
            }
            return changed ? getOrCreateTuple(std::move(concrete)) : id;
        }
        return id;
    }

    TypeID commonNumericType(TypeID lhs, TypeID rhs) const noexcept {
        if (lhs == kErrorType || rhs == kErrorType) return kErrorType;
        if (!isNumeric(lhs) || !isNumeric(rhs))     return kErrorType;
        if (lhs == rhs)                             return lhs;
        if (lhs == kUntypedIntType)                 return rhs;
        if (rhs == kUntypedIntType)                 return lhs;
        if (lhs == kUntypedFloatType && (rhs == kDoubleType || rhs == kFloatType)) return rhs;
        if (rhs == kUntypedFloatType && (lhs == kDoubleType || lhs == kFloatType)) return lhs;
        if (get(lhs).kind == TypeKind::BitInt && isInteger(rhs)) return rhs;
        if (get(rhs).kind == TypeKind::BitInt && isInteger(lhs)) return lhs;
        return kErrorType;
    }

    bool isAssignable(TypeID target, TypeID source) const noexcept {
        if (target == kErrorType || source == kErrorType) return true;
        if (target == source || target == kAnyType)       return true;

        if (source == kUntypedIntType)   return isNumeric(target);
        if (source == kUntypedFloatType) return target == kDoubleType || target == kFloatType;
        if (source == kLoopResultType)   return target == kBoolType || target == kIntType;

        const TypeInfo& t = get(target);
        const TypeInfo& s = get(source);

        if (t.kind == TypeKind::BitInt) {
            if (t.bitWidth == 1 && !t.isSigned && source == kBoolType) return true;
            if (isInteger(source)) return true;
            return false;
        }
        if (s.kind == TypeKind::BitInt) {
            if (s.bitWidth == 1 && !s.isSigned && target == kBoolType) return true;
            if (isInteger(target)) return true;
            return false;
        }

        if (t.kind == TypeKind::Union) {
            if (s.kind == TypeKind::Union) {
                for (const TypeID se : s.elements) {
                    if (!isAssignable(target, se)) return false;
                }
                return true;
            }
            for (const TypeID te : t.elements) {
                if (isAssignable(te, source)) return true;
            }
            return false;
        }

        if (source == kEmptyArrayType && t.kind == TypeKind::Array) {
            return true;
        }

        if (t.kind == TypeKind::Phased) {
            if (s.kind == TypeKind::Phased) return isAssignable(t.inner, s.inner) && ((s.phaseMask & ~t.phaseMask) == 0);
            return false;
        }
        if (s.kind == TypeKind::Phased) return isAssignable(target, s.inner);

        if (t.kind == TypeKind::Exact) {
            return unwrapExact(source) == t.inner;
        }
        if (s.kind == TypeKind::Exact) {
            return isAssignable(target, s.inner);
        }

        if (t.kind == TypeKind::Intersection) {
            for (const TypeID elem : t.elements) {
                if (!isAssignable(elem, source)) {
                    return false;
                }
            }
            return true;
        }
        if (s.kind == TypeKind::Intersection) {
            for (const TypeID elem : s.elements) {
                if (isAssignable(target, elem)) {
                    return true;
                }
            }
            return false;
        }

        if (t.kind == TypeKind::Tuple && s.kind == TypeKind::Tuple &&
            t.elements.size() == s.elements.size()) {
            for (size_t i = 0; i < t.elements.size(); ++i) {
                if (!isAssignable(t.elements[i], s.elements[i])) {
                    return false;
                }
            }
            return true;
        }

        if (t.kind == TypeKind::RawPointer) {
            if (source == kNullType) return true;
            if (s.kind == TypeKind::RawPointer) {
                return t.inner == s.inner || t.inner == kUbyteType || s.inner == kUbyteType;
            }
            return false;
        }

        if (t.kind == TypeKind::Nullable) {
            return source == kNullType || isAssignable(t.inner, source);
        }
        if (t.kind == TypeKind::Exceptional) {
            return isAssignable(t.inner, source);
        }
        if (s.kind == TypeKind::Exceptional) {
            return isAssignable(target, s.inner);
        }
        if (t.kind == TypeKind::Lazy) {
            return isAssignable(t.inner, source);
        }
        if (s.kind == TypeKind::Lazy) {
            return isAssignable(target, s.inner);
        }
        if (t.kind == TypeKind::NonNull) {
            return s.kind == TypeKind::NonNull && isAssignable(t.inner, s.inner);
        }
        if (s.kind == TypeKind::NonNull) {
            return isAssignable(target, s.inner);
        }
        if (s.kind == TypeKind::Nullable) {
            return isAssignable(target, s.inner);
        }

        return false;
    }

    bool isExplicitCastAllowed(TypeID from, TypeID to) const noexcept {
        if (from == kErrorType || to == kErrorType || from == to) return true;
        if (isNumeric(from) && isNumeric(to))                     return true;
        if (to == kStringType || to == kAnyType || from == kAnyType || to == kNoneType) return true;

        const TypeInfo& f = get(from);
        const TypeInfo& t = get(to);

        if (f.kind == TypeKind::BitInt && to == kBoolType) return true;
        if (t.kind == TypeKind::BitInt && from == kBoolType) return true;

        if (f.kind == TypeKind::Union) {
            for (const TypeID elem : f.elements) {
                if (isExplicitCastAllowed(elem, to)) return true;
            }
            return false;
        }
        if (t.kind == TypeKind::Union) {
            for (const TypeID elem : t.elements) {
                if (isExplicitCastAllowed(from, elem)) return true;
            }
            return false;
        }

        if (f.kind == TypeKind::Phased) return isExplicitCastAllowed(f.inner, to);
        if (t.kind == TypeKind::Phased) return isExplicitCastAllowed(from, t.inner);

        if ((f.kind == TypeKind::Class || f.kind == TypeKind::Contract || f.kind == TypeKind::Template ||
             f.kind == TypeKind::Intersection || f.kind == TypeKind::Mark) &&
            (t.kind == TypeKind::Class || t.kind == TypeKind::Contract || t.kind == TypeKind::Template ||
             t.kind == TypeKind::Intersection || t.kind == TypeKind::Exact || t.kind == TypeKind::Mark)) {
            return true;
        }
        if ((f.kind == TypeKind::Template || f.kind == TypeKind::Intersection) &&
            (isNumeric(to) || to == kBoolType || to == kStringType)) {
            return true;
        }

        if (from == kNullType && t.kind == TypeKind::Nullable) return true;
        if (f.kind == TypeKind::Nullable && isExplicitCastAllowed(f.inner, to)) return true;
        if (t.kind == TypeKind::Nullable && isExplicitCastAllowed(from, t.inner)) return true;
        if (f.kind == TypeKind::NonNull && isExplicitCastAllowed(f.inner, to))  return true;
        if (t.kind == TypeKind::NonNull && isExplicitCastAllowed(from, t.inner))  return true;
        if (f.kind == TypeKind::Exceptional && isExplicitCastAllowed(f.inner, to)) return true;
        return false;
    }

private:
    void registerBuiltin(TypeID expectedId, TypeKind kind, std::string name) {
        types_.push_back(TypeInfo{
            .id = expectedId,
            .kind = kind,
            .name = std::move(name),
            .inner = kErrorType,
            .elements = {},
            .decl = nullptr
        });
        if (expectedId >= kNoneType && expectedId <= kAnyType) {
            byName_.emplace(types_.back().name, expectedId);
        }
    }

    TypeID internWrapper(TypeKind kind,
                         TypeID inner,
                         std::string_view suffix,
                         std::unordered_map<TypeID, TypeID>& cache) {
        if (inner == kErrorType) return kErrorType;
        if (auto it = cache.find(inner); it != cache.end()) return it->second;
        const TypeID id = static_cast<TypeID>(types_.size());
        std::string name = get(inner).name + std::string(suffix);
        types_.push_back(TypeInfo{
            .id = id,
            .kind = kind,
            .name = std::move(name),
            .inner = inner,
            .elements = {},
            .decl = nullptr
        });
        cache.emplace(inner, id);
        return id;
    }

    TypeID internGeneric1(TypeKind kind,
                          TypeID inner,
                          std::string_view prefix,
                          std::unordered_map<TypeID, TypeID>& cache) {
        if (inner == kErrorType) return kErrorType;
        if (auto it = cache.find(inner); it != cache.end()) return it->second;
        const TypeID id = static_cast<TypeID>(types_.size());
        std::string name = std::string(prefix) + "<" + get(inner).name + ">";
        types_.push_back(TypeInfo{
            .id = id,
            .kind = kind,
            .name = std::move(name),
            .inner = inner,
            .elements = {},
            .decl = nullptr
        });
        cache.emplace(inner, id);
        return id;
    }

    TypeID internComposite(TypeKind kind,
                           std::vector<TypeID> elems,
                           std::string_view open,
                           std::string_view sep,
                           std::string_view close,
                           std::unordered_map<std::string, TypeID>& cache) {
        std::string key;
        std::string display(open);
        for (size_t i = 0; i < elems.size(); ++i) {
            if (i > 0) {
                key += ',';
                display += sep;
            }
            key += std::to_string(elems[i]);
            display += get(elems[i]).name;
        }
        display += close;

        if (auto it = cache.find(key); it != cache.end()) return it->second;
        const TypeID id = static_cast<TypeID>(types_.size());
        types_.push_back(TypeInfo{
            .id = id,
            .kind = kind,
            .name = std::move(display),
            .inner = kErrorType,
            .elements = std::move(elems),
            .decl = nullptr
        });
        cache.emplace(std::move(key), id);
        return id;
    }

    std::vector<TypeInfo> types_;
    std::unordered_map<std::string, TypeID, TransparentStringHash, std::equal_to<>> byName_;
    std::unordered_map<std::string, TypeID, TransparentStringHash, std::equal_to<>> byFqn_;
    std::unordered_map<TypeID, TypeID> arrayCache_;
    std::unordered_map<TypeID, TypeID> nullableCache_;
    std::unordered_map<TypeID, TypeID> nonNullCache_;
    std::unordered_map<TypeID, TypeID> exceptionalCache_;
    std::unordered_map<TypeID, TypeID> lazyCache_;
    std::unordered_map<TypeID, TypeID> channelCache_;
    std::unordered_map<TypeID, TypeID> sharedCache_;
    std::unordered_map<TypeID, TypeID> incomingCache_;
    std::unordered_map<TypeID, TypeID> rawPointerCache_;
    std::unordered_map<TypeID, TypeID> exactCache_;
    std::unordered_map<uint16_t, TypeID> bitIntCache_;
    std::unordered_map<uint64_t, TypeID> phasedCache_;
    std::unordered_map<std::string, TypeID> tupleCache_;
    std::unordered_map<std::string, TypeID> unionCache_;
    std::unordered_map<std::string, TypeID> intersectionCache_;
    std::unordered_map<std::string, TypeID> genericParamCache_;
};

}