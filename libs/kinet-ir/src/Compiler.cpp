#include "kinet/ir/Compiler.hpp"
#include "kinet/sema/Marks.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>
#include <variant>

namespace kinet::ir {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

int64_t parseIntLexeme(std::string_view raw) {
    std::string clean;
    clean.reserve(raw.size());
    for (char c : raw) {
        if (c == '_') continue;
        if (c == 'u' || c == 'U' || c == 'l' || c == 'L') break;
        clean.push_back(c);
    }

    int base = 10;
    size_t start = 0;
    if (clean.size() >= 2 && clean[0] == '0' && (clean[1] == 'x' || clean[1] == 'X')) {
        base = 16;
        start = 2;
    } else if (clean.size() >= 2 && clean[0] == '0' && (clean[1] == 'b' || clean[1] == 'B')) {
        base = 2;
        start = 2;
    }

    int64_t value = 0;
    std::from_chars(clean.data() + start, clean.data() + clean.size(), value, base);
    return value;
}

double parseFloatLexeme(std::string_view raw) {
    std::string clean;
    clean.reserve(raw.size());
    for (char c : raw) {
        if (c == '_') continue;
        if (c == 'f' || c == 'F') break;
        clean.push_back(c);
    }
    return std::strtod(clean.c_str(), nullptr);
}

std::string unescapeStringLexeme(std::string_view raw) {
    if (raw.size() >= 6 && raw.starts_with("\"\"\"") && raw.ends_with("\"\"\"")) {
        return std::string(raw.substr(3, raw.size() - 6));
    }
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        raw = raw.substr(1, raw.size() - 2);
    }

    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            switch (raw[++i]) {
                case 'n':  out.push_back('\n'); break;
                case 't':  out.push_back('\t'); break;
                case 'r':  out.push_back('\r'); break;
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                default:   out.push_back(raw[i]); break;
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

bool isDefaultPlaceholder(const frontend::Expr& expr) noexcept {
    const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node);
    return lit && lit->kind == frontend::TokenKind::KwAny;
}

}

std::string Compiler::mangleMethod(std::string_view clsName, const sema::MethodSig& sig) {
    std::string key;
    key.reserve(clsName.size() + sig.name.size() + 8);
    key.append(clsName);
    key.append("::");
    key.append(sig.name);
    if (sig.unifier != "0") {
        key.push_back('^');
        key.append(sig.unifier);
    }
    return key;
}

std::string Compiler::vtableKey(const sema::MethodSig& sig) const {
    return vtableKeyWithParamSubst(sig, sema::kErrorType, sema::kErrorType);
}

std::string Compiler::vtableKeyWithParamSubst(const sema::MethodSig& sig, sema::TypeID fromTid, sema::TypeID toTid) const {
    std::string key = std::string(sig.name) + "^" + std::string(sig.unifier) + "#";
    for (size_t i = 0; i < sig.params.size(); ++i) {
        if (i > 0) key.push_back(',');
        sema::TypeID pt = sig.params[i].type;
        if (sema_) {
            while (pt != sema::kErrorType) {
                const auto k = sema_->types.get(pt).kind;
                if (k == sema::TypeKind::Nullable || k == sema::TypeKind::NonNull) {
                    pt = sema_->types.get(pt).inner;
                } else {
                    break;
                }
            }
        }
        if (fromTid != sema::kErrorType && pt == fromTid) {
            pt = toTid;
        }
        key += std::to_string(pt);
    }
    if (sema_ && sig.ownerTypeId != sema::kErrorType) {
        if (const sema::ClassSymbol* owner = sema_->findClassByType(sig.ownerTypeId)) {
            for (const auto& other : owner->methods) {
                if (&other != &sig && other.name == sig.name &&
                    other.unifier == sig.unifier && other.params.size() == sig.params.size() &&
                    other.returnType != sig.returnType) {
                    bool sameParams = true;
                    for (size_t i = 0; i < sig.params.size(); ++i) {
                        if (sig.params[i].type != other.params[i].type) { sameParams = false; break; }
                    }
                    if (sameParams) {
                        key += "->" + std::to_string(sig.returnType);
                        break;
                    }
                }
            }
        }
    }
    return key;
}

uint8_t Compiler::slotWidth(sema::TypeID type) const noexcept {
    if (type == sema::kNoneType || type == sema::kErrorType) return 0;
    if (type == sema::kStringType) return kStringSlots;

    const sema::TypeInfo& info = sema_->types.get(type);
    if (info.kind == sema::TypeKind::Nullable || info.kind == sema::TypeKind::NonNull ||
        info.kind == sema::TypeKind::Exact || info.kind == sema::TypeKind::Phased) {
        return slotWidth(info.inner);
    }
    if (info.kind == sema::TypeKind::Tuple) {
        uint8_t total = 0;
        for (const sema::TypeID e : info.elements) {
            total = static_cast<uint8_t>(total + slotWidth(e));
        }
        return total;
    }
    if (info.kind == sema::TypeKind::Exceptional) {
        return static_cast<uint8_t>(slotWidth(info.inner) + 1);
    }
    if (info.kind == sema::TypeKind::Union) {
        uint8_t maxW = 1;
        for (const sema::TypeID e : info.elements) {
            maxW = std::max(maxW, slotWidth(e));
        }
        return static_cast<uint8_t>(1 + maxW);
    }
    return 1;
}

bool Compiler::isHeapRefType(sema::TypeID type) const noexcept {
    if (type == sema::kErrorType || type == sema::kStringType) return false;
    const sema::TypeInfo& info = sema_->types.get(sema_->types.unwrapExact(type));
    if (info.kind == sema::TypeKind::Channel || info.kind == sema::TypeKind::Shared ||
        info.kind == sema::TypeKind::Incoming || info.kind == sema::TypeKind::RawPointer) {
        return false;
    }
    if (isHandleClass(info.name)) return false;
    if (sema_->types.unwrapExact(type) == sema::kAnyType) return true;
    return info.kind == sema::TypeKind::Class ||
           info.kind == sema::TypeKind::Frame ||
           info.kind == sema::TypeKind::Contract ||
           info.kind == sema::TypeKind::Template ||
           info.kind == sema::TypeKind::Self ||
           info.kind == sema::TypeKind::Intersection ||
           info.kind == sema::TypeKind::Mark ||
           info.kind == sema::TypeKind::Array ||
           (info.kind == sema::TypeKind::Nullable && isHeapRefType(info.inner)) ||
           (info.kind == sema::TypeKind::NonNull && isHeapRefType(info.inner));
}

sema::TypeID Compiler::exprType(const frontend::Expr& expr) const noexcept {
    if (auto it = sema_->exprTypes.find(&expr); it != sema_->exprTypes.end()) {
        return it->second;
    }
    return sema::kErrorType;
}

const Compiler::ClassLayout* Compiler::findLayout(sema::TypeID type) const noexcept {
    sema::TypeID base = sema_->types.unwrapExact(type);
    while (base != sema::kErrorType) {
        const sema::TypeInfo& info = sema_->types.get(base);
        if (info.kind == sema::TypeKind::Nullable || info.kind == sema::TypeKind::NonNull || info.kind == sema::TypeKind::Exact) {
            base = info.inner;
        } else {
            break;
        }
    }
    if (auto it = layouts_.find(base); it != layouts_.end()) {
        return &it->second;
    }
    return nullptr;
}

const Compiler::FieldLayout* Compiler::findFieldLayout(sema::TypeID objType,
                                                       std::string_view fieldName) const noexcept {
    if (const ClassLayout* layout = findLayout(objType)) {
        if (auto it = layout->fields.find(fieldName); it != layout->fields.end()) {
            return &it->second;
        }
    }
    return nullptr;
}

void Compiler::compileMarkLayouts(const std::vector<const frontend::Program*>& programs) {
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || !clsDecl->isMark) continue;
            const sema::ClassSymbol* sym = sema_->findClassByDecl(clsDecl);
            if (!sym || layouts_.contains(sym->typeId)) continue;

            const auto clsIdx = static_cast<uint16_t>(module_.classes.size());
            ClassMetadata meta{.name = std::string(clsDecl->name), .typeId = sym->typeId, .totalSlots = 0};
            ClassLayout layout{.classIdx = clsIdx};
            for (const auto& f : clsDecl->fields) {
                auto fit = sym->fields.find(f.name);
                if (fit == sym->fields.end()) continue;
                const uint8_t w = std::max<uint8_t>(1, slotWidth(fit->second.type));
                const uint8_t off = static_cast<uint8_t>(layout.totalSlots);
                if (fit->second.type == sema::kStringType) meta.stringFieldOffsets.push_back(off);
                FieldLayout fl{.slotOffset = off, .slots = w, .type = fit->second.type, .decl = &f};
                layout.fields.emplace(f.name, fl);
                layout.orderedFields.push_back(fl);
                layout.totalSlots = static_cast<uint16_t>(layout.totalSlots + w);
            }
            if (layout.totalSlots > 255u) {
            reportError("Class '" + std::string(clsDecl->name) + "' exceeds 255-slot field limit", core::Span{});
        }
        meta.totalSlots = layout.totalSlots;
            module_.classes.push_back(std::move(meta));
            layouts_.emplace(sym->typeId, std::move(layout));
        }
    }
}

void Compiler::buildClassLayouts(const std::vector<const frontend::Program*>& programs) {
    auto isStringLike = [&](sema::TypeID tid) -> bool {
        while (tid != sema::kErrorType) {
            if (tid == sema::kStringType) return true;
            const auto& info = sema_->types.get(tid);
            if (info.kind == sema::TypeKind::Nullable || info.kind == sema::TypeKind::NonNull ||
                info.kind == sema::TypeKind::Exact || info.kind == sema::TypeKind::Phased) {
                tid = info.inner;
            } else {
                return false;
            }
        }
        return false;
    };
    auto recordFieldGcAndStrings = [&](auto&& self, sema::TypeID ft, uint16_t baseOff, ClassMetadata& meta) -> void {
        if (isStringLike(ft)) {
            meta.stringFieldOffsets.push_back(baseOff);
            return;
        }
        if (isHeapRefType(ft)) {
            meta.refFieldOffsets.push_back(baseOff);
            if (baseOff < 64u) meta.refFieldMask |= (uint64_t(1) << baseOff);
            return;
        }
        const auto& info = sema_->types.get(ft);
        if (info.kind == sema::TypeKind::Tuple) {
            uint16_t off = baseOff;
            for (const sema::TypeID e : info.elements) {
                self(self, e, off, meta);
                off = static_cast<uint16_t>(off + slotWidth(e));
            }
        } else if (info.kind == sema::TypeKind::Exceptional) {
            self(self, info.inner, baseOff, meta);
            const uint16_t exOff = static_cast<uint16_t>(baseOff + slotWidth(info.inner));
            meta.refFieldOffsets.push_back(exOff);
            if (exOff < 64u) meta.refFieldMask |= (uint64_t(1) << exOff);
        } else if (info.kind == sema::TypeKind::Union) {
            UnionFieldSlot uf;
            uf.tagOffset = baseOff;
            for (const sema::TypeID e : info.elements) {
                if (e == sema::kStringType) uf.hasString = true;
                else if (isHeapRefType(e)) uf.refTags.push_back(e);
            }
            if (uf.hasString || !uf.refTags.empty()) {
                meta.unionFieldSlots.push_back(std::move(uf));
            }
        }
    };

    std::unordered_set<sema::TypeID> fieldVisited;
    auto addFieldsOf = [&](auto&& self, const sema::ClassSymbol& sym, ClassLayout& layout, ClassMetadata& meta) -> void {
        if (!fieldVisited.insert(sym.typeId).second) return;
        for (const sema::TypeID baseId : sym.bases) {
            if (const sema::ClassSymbol* baseSym = sema_->findClassByType(baseId)) {
                if (!baseSym->isContract && !baseSym->isTemplate) {
                    if (!layout.baseFieldOffsets.contains(baseId)) {
                        layout.baseFieldOffsets.emplace(baseId, static_cast<uint8_t>(layout.totalSlots));
                    }
                    self(self, *baseSym, layout, meta);
                }
            }
        }
        for (const std::string_view fname : sym.fieldOrder) {
            auto fit = sym.fields.find(fname);
            if (fit == sym.fields.end()) continue;
            if (fit->second.isClassManage) {
                if (!layout.enumEntrySlots.contains(fname) && !layout.staticFieldSlots.contains(fname)) {
                    layout.staticFieldSlots.emplace(fname, allocGlobalSlots(fit->second.type));
                }
                continue;
            }

            if (fit->second.isChain) {
                for (const auto& [bTid, bOff] : layout.baseFieldOffsets) {
                    const sema::ClassSymbol* bSym = sema_->findClassByType(bTid);
                    if (bSym && bSym->decl && bSym->decl->name == fit->second.chainTargetBase) {
                        if (const ClassLayout* bLay = findLayout(bTid)) {
                            if (auto bfit = bLay->fields.find(fit->second.chainTargetField); bfit != bLay->fields.end()) {
                                FieldLayout aliasFl = bfit->second;
                                aliasFl.slotOffset = static_cast<uint8_t>(bOff + bfit->second.slotOffset);
                                aliasFl.decl = nullptr;
                                layout.fields[fname] = aliasFl;
                                break;
                            }
                        }
                    }
                }
                continue;
            }

            if (layout.fields.contains(fname)) {
                const uint8_t w = std::max<uint8_t>(1, slotWidth(fit->second.type));
                const uint8_t off = static_cast<uint8_t>(layout.totalSlots);
                recordFieldGcAndStrings(recordFieldGcAndStrings, fit->second.type, off, meta);
                FieldLayout fl{.slotOffset = off, .slots = w, .type = fit->second.type, .decl = fit->second.decl};
                layout.orderedFields.push_back(fl);
                if (fit->second.memoryColor == sema::MemoryColor::Scoped && isHeapRefType(fit->second.type)) {
                    layout.scopedFields.push_back(fl);
                }
                layout.totalSlots = static_cast<uint16_t>(layout.totalSlots + w);
                continue;
            }

            const uint8_t w = std::max<uint8_t>(1, slotWidth(fit->second.type));
            const uint8_t off = static_cast<uint8_t>(layout.totalSlots);
            recordFieldGcAndStrings(recordFieldGcAndStrings, fit->second.type, off, meta);
            FieldLayout fl{
                .slotOffset = off,
                .slots = w,
                .type = fit->second.type,
                .decl = fit->second.decl
            };
            layout.fields.emplace(fname, fl);
            layout.orderedFields.push_back(fl);
            if (fit->second.memoryColor == sema::MemoryColor::Scoped && isHeapRefType(fit->second.type)) {
                layout.scopedFields.push_back(fl);
            }
            layout.totalSlots = static_cast<uint16_t>(layout.totalSlots + w);
        }
    };

    auto isOptionalCoreClass = [&](const sema::ClassSymbol* sym) -> bool {
        if (!sym || sym->namespaceName != "kinet.core" || includeCoreEnums_) return false;
        if (sym->isEnum) return true;
        if (!sym->decl) return false;
        const std::string_view n = sym->decl->name;
        return n == "Platform" || n == "Dependency" || n == "Plugin" || n == "Repository" || n == "NativeLib";
    };

    auto addClassLayoutFor = [&](const sema::ClassSymbol* sym) {
        if (!sym || !sym->decl || !sym->decl->genericParams.empty() || sym->isMark || sym->isMarkProcessor || sym->decl->isProps || isHandleClass(sym->decl->name)) return;
        if (isOptionalCoreClass(sym)) return;
        if (layouts_.contains(sym->typeId)) return;
        const frontend::ClassDecl* clsDecl = sym->decl;

        const auto clsIdx = static_cast<uint16_t>(module_.classes.size());
        ClassMetadata meta{
            .name = std::string(clsDecl->name),
            .typeId = sym->typeId,
            .totalSlots = 0,
            .stringFieldOffsets = {},
            .refFieldOffsets = {}
        };
        ClassLayout layout{.classIdx = clsIdx};

        if (clsDecl->isEnum) {
            layout.fields.emplace("ordinal", FieldLayout{
                .slotOffset = 0, .slots = 1, .type = sema::kIntType, .decl = nullptr
            });
            layout.fields.emplace("name", FieldLayout{
                .slotOffset = 1, .slots = kStringSlots, .type = sema::kStringType, .decl = nullptr
            });
            meta.stringFieldOffsets.push_back(1);
            layout.totalSlots = static_cast<uint16_t>(1 + kStringSlots);

            for (const auto& entry : clsDecl->enumEntries) {
                const uint16_t gSlot = module_.globalSlots++;
                module_.globalRefSlots.push_back(gSlot);
                layout.enumEntrySlots.emplace(entry.name, gSlot);
            }
            if (clsDecl->name == "Access") {
                if (auto it = layout.enumEntrySlots.find("PUBLIC"); it != layout.enumEntrySlots.end()) {
                    module_.accessEnumGlobalBase = it->second;
                }
            } else if (clsDecl->name == "MemoryColor") {
                if (auto it = layout.enumEntrySlots.find("VALUE"); it != layout.enumEntrySlots.end()) {
                    module_.memoryColorEnumGlobalBase = it->second;
                }
            } else if (clsDecl->name == "DeferKind") {
                if (auto it = layout.enumEntrySlots.find("ALWAYS"); it != layout.enumEntrySlots.end()) {
                    module_.deferKindEnumGlobalBase = it->second;
                }
            }
        }

        meta.isContract = sym->isContract;
        meta.isAbstract = sym->isAbstract;
        if (sym->isPacked) {
            meta.isPacked = true;
            meta.packedByteSize = sym->packedByteSize;
            layout.totalSlots = std::max<uint16_t>(1, static_cast<uint16_t>((sym->packedTotalBits + 63u) / 64u));
            for (const std::string_view fname : sym->fieldOrder) {
                auto fit = sym->fields.find(fname);
                if (fit == sym->fields.end() || fit->second.isClassManage) continue;
                const auto bfIdx = static_cast<int16_t>(meta.bitFields.size());
                meta.bitFields.push_back(BitFieldDesc{
                    .bitOffset = fit->second.bitOffset,
                    .bitWidth = fit->second.bitWidth,
                    .isSigned = fit->second.isBitSigned
                });
                FieldLayout fl{
                    .slotOffset = 0,
                    .slots = 1,
                    .type = fit->second.type,
                    .decl = fit->second.decl,
                    .bitFieldIdx = bfIdx
                };
                layout.fields.emplace(fname, fl);
                layout.orderedFields.push_back(fl);
            }
        } else {
            fieldVisited.clear();
            addFieldsOf(addFieldsOf, *sym, layout, meta);
        }
        if (layout.totalSlots > 255u) {
            reportError("Class '" + std::string(clsDecl->name) + "' exceeds 255-slot field limit", core::Span{});
        }
        meta.totalSlots = layout.totalSlots;
        if ((sym->namespaceName == "kinet.core" && (clsDecl->name == "AtomicInt" || clsDecl->name == "AtomicBool" || clsDecl->name == "MutexLock")) ||
            (sym->namespaceName == "kinet.io" && (clsDecl->name == "File" || clsDecl->name == "FileReader" || clsDecl->name == "FileWriter" || clsDecl->name == "PrintWriter" || clsDecl->name == "Scanner")) ||
            (sym->namespaceName == "kinet.net.http" && (clsDecl->name == "HttpClient" || clsDecl->name == "HttpResponse" || clsDecl->name == "HttpServer" || clsDecl->name == "HttpContext"))) {
            if (meta.totalSlots == 0) meta.totalSlots = 1;
            layout.totalSlots = meta.totalSlots;
        }
        if (sym->namespaceName == "kinet.db" && (clsDecl->name == "Connection" || clsDecl->name == "PreparedStatement" || clsDecl->name == "ResultSet" || clsDecl->name == "Transaction")) {
            meta.totalSlots = static_cast<uint16_t>(meta.totalSlots + 1);
            layout.totalSlots = meta.totalSlots;
        }
        if (clsDecl->name == "PhaseConflictException") {
            module_.phaseConflictClassIdx = clsIdx;
        }

        module_.classes.push_back(std::move(meta));
        layouts_.emplace(sym->typeId, std::move(layout));
    };

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl) continue;
            addClassLayoutFor(sema_->findClassByDecl(clsDecl));
        }
    }
    for (const sema::ClassSymbol* genSym : sema_->generatedClasses) {
        addClassLayoutFor(genSym);
    }

    std::unordered_set<sema::TypeID> baseVisited;
    auto collectBases = [&](auto&& self, const sema::ClassSymbol& sym, std::vector<uint16_t>& out) -> void {
        if (!baseVisited.insert(sym.typeId).second) return;
        for (const sema::TypeID baseId : sym.bases) {
            if (const ClassLayout* bl = findLayout(baseId)) {
                if (std::find(out.begin(), out.end(), bl->classIdx) == out.end()) {
                    out.push_back(bl->classIdx);
                }
            }
            if (const sema::ClassSymbol* baseSym = sema_->findClassByType(baseId)) {
                self(self, *baseSym, out);
            }
        }
    };
    for (const auto& [tid, lay] : layouts_) {
        if (const sema::ClassSymbol* sym = sema_->findClassByType(tid)) {
            baseVisited.clear();
            collectBases(collectBases, *sym, module_.classes[lay.classIdx].baseClassIndices);
        }
    }
}

CompileResult Compiler::compile(const frontend::Program& program, const sema::SemaContext& sema) {
    return compile(std::vector<const frontend::Program*>{&program}, sema);
}

CompileResult Compiler::compile(const std::vector<const frontend::Program*>& programs, const sema::SemaContext& sema) {
    sema_ = &sema;
    module_ = BytecodeModule{};
    errors_.clear();
    sigToFuncIdx_.clear();
    layouts_.clear();
    lazyMethodSlots_.clear();
    reflectTypeMap_.clear();
    cellClassCache_.clear();
    isProcessorCompile_ = false;

    includeCoreEnums_ = sema_->userUsesReflection || sema_->userUsesPlatform;

    bool importAll = false;
    std::unordered_set<std::string> importedNamespaces;
    std::unordered_set<std::string> importedRecursiveNamespaces;
    std::unordered_set<std::string> importedFqns;
    for (const frontend::Program* p : programs) {
        if (!p) continue;
        for (const auto& imp : p->imports) {
            if ((imp.isWildcard || imp.isRecursiveWildcard) && imp.path.empty()) {
                importAll = true;
                continue;
            }
            std::string ns;
            for (size_t i = 0; i < imp.path.size(); ++i) {
                if (i > 0) ns.push_back('.');
                ns.append(imp.path[i]);
            }
            if (imp.isRecursiveWildcard) {
                importedRecursiveNamespaces.insert(std::move(ns));
            } else if (imp.isWildcard) {
                importedNamespaces.insert(std::move(ns));
            } else if (imp.symbol) {
                importedFqns.insert(ns + "." + std::string(*imp.symbol));
                if (imp.path.size() >= 2) {
                    std::string parentNs;
                    for (size_t i = 0; i + 1 < imp.path.size(); ++i) {
                        if (i > 0) parentNs.push_back('.');
                        parentNs.append(imp.path[i]);
                    }
                    importedFqns.insert(parentNs + "." + std::string(*imp.symbol));
                    importedNamespaces.insert(std::move(parentNs));
                } else {
                    importedFqns.insert(std::string(*imp.symbol));
                }
            } else {
                importedFqns.insert(ns);
                if (imp.path.size() >= 2) {
                    std::string parentNs;
                    for (size_t i = 0; i + 1 < imp.path.size(); ++i) {
                        if (i > 0) parentNs.push_back('.');
                        parentNs.append(imp.path[i]);
                    }
                    importedNamespaces.insert(std::move(parentNs));
                }
            }
        }
    }
    auto isStdlibProgram = [](const frontend::Program* p) noexcept -> bool {
        if (!p || p->namespacePath.empty()) return false;
        return p->namespacePath[0] == "kinet";
    };
    std::vector<const frontend::Program*> allForLayouts;
    if (importAll) {
        allForLayouts = programs;
    } else {
        for (const frontend::Program* p : programs) {
            if (!isStdlibProgram(p)) allForLayouts.push_back(p);
        }
        if (allForLayouts.empty()) allForLayouts = programs;
    }
    std::vector<const frontend::Program*> markPrograms = programs;
    auto matchesRecursiveNs = [&](const std::string& ns) {
        for (const auto& rns : importedRecursiveNamespaces) {
            if (ns == rns || ns.starts_with(rns + ".")) return true;
        }
        return false;
    };
    for (const sema::ClassSymbol* genCls : sema_->generatedClasses) {
        if (genCls && genCls->namespaceName == "kinet.util") {
            importedFqns.insert("kinet.util.Random");
            importedFqns.insert("kinet.util.Math");
            importedFqns.insert("kinet.util.Time");
            break;
        }
    }
    for (const auto& [fqn, sym] : sema_->classes) {
        if (sym.program && (importAll || sym.namespaceName == "kinet.core" || sym.namespaceName == "kinet.io" ||
                            importedNamespaces.contains(sym.namespaceName) || importedFqns.contains(fqn) ||
                            matchesRecursiveNs(sym.namespaceName))) {
            if (std::find(markPrograms.begin(), markPrograms.end(), sym.program) == markPrograms.end()) {
                markPrograms.push_back(sym.program);
            }
            if (sym.isEnum && !includeCoreEnums_) continue;
            if (sym.namespaceName == "kinet.core" && !includeCoreEnums_ && sym.decl) {
                const std::string_view n = sym.decl->name;
                if (n == "Platform" || n == "Dependency" || n == "Plugin" || n == "Repository" || n == "NativeLib") continue;
            }
            if (!sym.isMark && !sym.isMarkProcessor && !isHandleClass(sym.decl ? sym.decl->name : std::string_view{})) {
                if (std::find(allForLayouts.begin(), allForLayouts.end(), sym.program) == allForLayouts.end()) {
                    allForLayouts.push_back(sym.program);
                }
            }
        }
    }
    buildClassLayouts(allForLayouts);
    compileMarkLayouts(markPrograms);

    std::vector<const sema::ClassSymbol*> targetClasses;
    std::unordered_set<const sema::ClassSymbol*> seenTargetClasses;
    for (const frontend::Program* program : allForLayouts) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || !clsDecl->genericParams.empty() || clsDecl->isMark || clsDecl->isMarkProcessor || clsDecl->isProps || isHandleClass(clsDecl->name)) continue;
            if (const sema::ClassSymbol* cls = sema_->findClassByDecl(clsDecl)) {
                if (cls->namespaceName == "kinet.core" && !includeCoreEnums_) {
                    if (cls->isEnum) continue;
                    const std::string_view n = clsDecl->name;
                    if (n == "Platform" || n == "Dependency" || n == "Plugin" || n == "Repository" || n == "NativeLib") continue;
                }
                if (seenTargetClasses.insert(cls).second) targetClasses.push_back(cls);
            }
        }
    }
    for (const sema::ClassSymbol* genCls : sema_->generatedClasses) {
        if (genCls && genCls->decl && !genCls->isMark && !genCls->isMarkProcessor && !isHandleClass(genCls->decl->name)) {
            if (seenTargetClasses.insert(genCls).second) targetClasses.push_back(genCls);
        }
    }

    bool hasEnumEntries = false;
    for (const sema::ClassSymbol* cls : targetClasses) {
        const frontend::ClassDecl* clsDecl = cls->decl;
        if (clsDecl->isEnum && !clsDecl->enumEntries.empty()) {
            hasEnumEntries = true;
        }
        if (auto lit = layouts_.find(cls->typeId); lit != layouts_.end() && !lit->second.staticFieldSlots.empty()) {
            hasEnumEntries = true;
        }

        bool hasExplicitCtor = false;
        for (const auto& sig : cls->methods) {
            if (!sig.decl || sig.isEmbody || sig.isExtern) continue;
            if (!sig.decl->genericParams.empty() && !sig.isGenericInstance) continue;
            if (sig.decl->isConstructor && !sig.isClassManage) hasExplicitCtor = true;
            if (sig.decl->isConstructor && sig.isClassManage) hasEnumEntries = true;

            const auto idx = static_cast<uint16_t>(module_.functions.size());
            std::string name = mangleMethod(clsDecl->name, sig);
            if (module_.funcIndex.contains(name)) {
                name += "#" + std::to_string(idx);
            }
            module_.funcIndex.emplace(name, idx);
            sigToFuncIdx_.emplace(&sig, idx);

            if (sig.decl->isDestructor) {
                if (auto lit = layouts_.find(cls->typeId); lit != layouts_.end()) {
                    lit->second.userDtorFuncIdx = idx;
                }
            }

            if (sig.isLazy) {
                const uint16_t flagG = module_.globalSlots++;
                const uint16_t valG  = allocGlobalSlots(sig.returnType);
                lazyMethodSlots_.emplace(&sig, LazyMethodSlots{
                    .flagGlobal = flagG, .valGlobal = valG, .funcIdx = idx
                });
            }
            FunctionChunk fn;
            fn.name = std::move(name);
            sema::TypeID bodyRetType = sig.returnType;
            if (sig.isAsync && sema_->types.get(sig.returnType).kind == sema::TypeKind::Incoming) {
                bodyRetType = sema_->types.get(sig.returnType).inner;
            }
            fn.returnSlots = slotWidth(bodyRetType);
            module_.functions.push_back(std::move(fn));
        }

        if (auto lit = layouts_.find(cls->typeId); lit != layouts_.end()) {
            if (lit->second.userDtorFuncIdx || !lit->second.scopedFields.empty() || isThreadClassOrSubclass(*cls)) {
                const auto didx = static_cast<uint16_t>(module_.functions.size());
                std::string dname = std::string(clsDecl->name) + "::$destroy";
                if (module_.funcIndex.contains(dname)) dname += "#" + std::to_string(didx);
                module_.funcIndex.emplace(dname, didx);
                FunctionChunk dfn;
                dfn.name = std::move(dname);
                dfn.paramSlots = 1;
                dfn.returnSlots = 0;
                module_.functions.push_back(std::move(dfn));
                lit->second.destroyFuncIdx = didx;
            }
        }

        if (!hasExplicitCtor && !cls->isContract) {
            if (auto lit = layouts_.find(cls->typeId); lit != layouts_.end()) {
                const auto idx = static_cast<uint16_t>(module_.functions.size());
                std::string name = std::string(clsDecl->name) + "::$init";
                if (module_.funcIndex.contains(name)) {
                    name += "#" + std::to_string(idx);
                }
                module_.funcIndex.emplace(name, idx);
                FunctionChunk fn;
                fn.name = std::move(name);
                fn.paramSlots = 1;
                fn.returnSlots = 0;
                module_.functions.push_back(std::move(fn));
                lit->second.defaultCtorFuncIdx = idx;
            }
        }

        if (auto lit = layouts_.find(cls->typeId); lit != layouts_.end()) {
            uint16_t zeroArgCtor = 0xFFFFu;
            if (!cls->isContract && !cls->isAbstract && !clsDecl->isEnum && !clsDecl->isFrame && !clsDecl->isMark) {
                if (hasExplicitCtor) {
                    for (const auto& sig : cls->methods) {
                        if (sig.decl && sig.decl->isConstructor && !sig.isClassManage && sig.params.empty()) {
                            if (auto fit = sigToFuncIdx_.find(&sig); fit != sigToFuncIdx_.end()) {
                                zeroArgCtor = fit->second;
                                break;
                            }
                        }
                    }
                } else if (lit->second.defaultCtorFuncIdx) {
                    zeroArgCtor = *lit->second.defaultCtorFuncIdx;
                }
            }
            module_.classes[lit->second.classIdx].zeroArgCtorFuncIdx = zeroArgCtor;
        }
    }

    struct RuntimeExecReg {
        const sema::ClassSymbol* procCls = nullptr;
        const sema::MethodSig* sig = nullptr;
        uint16_t funcIdx = 0;
    };
    std::vector<RuntimeExecReg> runtimeExecRegs;
    {
        std::unordered_set<const sema::ClassSymbol*> seenProcs;
        for (const frontend::Program* program : markPrograms) {
            if (!program) continue;
            for (const auto& decl : program->declarations) {
                const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
                if (!clsDecl || !clsDecl->isMarkProcessor) continue;
                const sema::ClassSymbol* cls = sema_->findClassByDecl(clsDecl);
                if (!cls || !seenProcs.insert(cls).second) continue;
                for (const auto& sig : cls->methods) {
                    if (!sig.decl || sig.isEmbody || sig.name != "runtimeExecute") continue;
                    const auto idx = static_cast<uint16_t>(module_.functions.size());
                    std::string name = mangleMethod(clsDecl->name, sig);
                    if (module_.funcIndex.contains(name)) {
                        name += "#" + std::to_string(idx);
                    }
                    module_.funcIndex.emplace(name, idx);
                    sigToFuncIdx_.emplace(&sig, idx);
                    FunctionChunk fn;
                    fn.name = std::move(name);
                    fn.returnSlots = slotWidth(sig.returnType);
                    module_.functions.push_back(std::move(fn));
                    runtimeExecRegs.push_back(RuntimeExecReg{cls, &sig, idx});
                }
            }
        }
    }

    if (hasEnumEntries) {
        const auto initIdx = static_cast<uint16_t>(module_.functions.size());
        module_.funcIndex.emplace("$module_init", initIdx);
        FunctionChunk initFn;
        initFn.name = "$module_init";
        module_.functions.push_back(std::move(initFn));
        module_.initFuncIdx = initIdx;
    }

    for (const sema::ClassSymbol* cls : targetClasses) {
        if (auto lit = layouts_.find(cls->typeId); lit != layouts_.end()) {
            if (lit->second.defaultCtorFuncIdx) {
                compileDefaultConstructor(*cls, lit->second, *lit->second.defaultCtorFuncIdx);
            }
            if (lit->second.destroyFuncIdx) {
                compileDestroyWrapper(*cls, lit->second, *lit->second.destroyFuncIdx);
            }
        }
        for (const auto& sig : cls->methods) {
            if (auto fit = sigToFuncIdx_.find(&sig); fit != sigToFuncIdx_.end()) {
                compileMethod(*cls, sig, fit->second);
            }
        }
        // Flexible entry point: if a concrete class inherits a non-embody `main` / `startProgram`
        // from a contract or base class without overriding it, emit `ClassName::main` so it can run directly.
        if (!cls->isContract && !cls->isAbstract && !cls->isEnum && !cls->isTemplate && !cls->isMark &&
            !cls->isLambdaContract && cls->decl && !cls->bases.empty()) {
            bool hasOwnEntry = false;
            for (const auto& sig : cls->methods) {
                if ((sig.name == "main" || sig.name == "startProgram") && !sig.isEmbody) {
                    hasOwnEntry = true;
                    break;
                }
            }
            if (!hasOwnEntry) {
                const sema::MethodSig* inheritedEntry = nullptr;
                std::unordered_set<sema::TypeID> vis;
                std::vector<sema::TypeID> stack = cls->bases;
                while (!stack.empty() && !inheritedEntry) {
                    const sema::TypeID bt = stack.back();
                    stack.pop_back();
                    if (!vis.insert(bt).second) continue;
                    if (const sema::ClassSymbol* bCls = sema_->findClassByType(bt)) {
                        for (const auto& bm : bCls->methods) {
                            if ((bm.name == "main" || bm.name == "startProgram") && !bm.isEmbody && bm.decl && bm.decl->body) {
                                inheritedEntry = &bm;
                                break;
                            }
                        }
                        for (const sema::TypeID p : bCls->bases) stack.push_back(p);
                    }
                }
                if (inheritedEntry) {
                    FunctionChunk chunk;
                    chunk.name = std::string(cls->decl->name) + "::" + std::string(inheritedEntry->name);
                    if (!inheritedEntry->params.empty()) chunk.entryArgSlot = 1;
                    const uint16_t fnIdx = static_cast<uint16_t>(module_.functions.size());
                    module_.funcIndex.emplace(chunk.name, fnIdx);
                    module_.functions.push_back(std::move(chunk));
                    compileMethod(*cls, *inheritedEntry, fnIdx);
                }
            }
        }
    }

    for (const auto& re : runtimeExecRegs) {
        compileMethod(*re.procCls, *re.sig, re.funcIdx);
    }

    populateVtables(allForLayouts);

    if (module_.initFuncIdx) {
        compileEnumInit(allForLayouts, *module_.initFuncIdx);
    }

    populateRuntimeReflection(allForLayouts);

    if (!runtimeExecRegs.empty()) {
        auto readOrderPriority = [&](const frontend::ClassDecl* decl) -> int32_t {
            if (!decl) return 0;
            for (const auto& m : decl->marks) {
                if (m.name == "order" && !m.args.empty() && m.args[0].value) {
                    if (const auto iv = tryEvalConstInt(*m.args[0].value)) {
                        return static_cast<int32_t>(*iv);
                    }
                }
            }
            return 0;
        };

        struct PreparedExec {
            uint16_t funcIdx = 0;
            std::string markKebab{};
            uint8_t targetMask = 0;
            int32_t procOrder = 0;
            int32_t markOrder = 0;
        };
        std::vector<PreparedExec> prepared;
        for (const auto& re : runtimeExecRegs) {
            if (!re.sig || re.sig->params.size() != 2) continue;
            const sema::TypeInfo& p0 = sema_->types.get(re.sig->params[0].type);
            if (p0.kind != sema::TypeKind::Mark) continue;
            const sema::ClassSymbol* markSym = sema_->findClassByType(re.sig->params[0].type);
            if (!markSym || !markSym->isRuntimeMark) continue;
            const std::string_view p1Name = sema_->types.get(re.sig->params[1].type).name;
            uint8_t mask = 0;
            if (p1Name == "Class" || p1Name == "TypeMeta") mask = 1u;
            else if (p1Name == "RuntimeField" || p1Name == "FieldMeta") mask = 2u;
            else if (p1Name == "RuntimeMethod" || p1Name == "MethodMeta") mask = 4u;
            else if (p1Name == "RuntimeParam" || p1Name == "ParamMeta") mask = 8u;
            else if (p1Name == "ReflectTarget") mask = 15u;
            if (mask == 0) continue;
            prepared.push_back(PreparedExec{
                .funcIdx = re.funcIdx,
                .markKebab = sema::pascalToKebab(p0.name),
                .targetMask = mask,
                .procOrder = readOrderPriority(re.procCls ? re.procCls->decl : nullptr),
                .markOrder = readOrderPriority(markSym->decl)
            });
        }

        struct BootSortable {
            RuntimeBootstrapEntry entry{};
            int32_t procOrder = 0;
            int32_t markOrder = 0;
            size_t seq = 0;
        };
        std::vector<BootSortable> items;
        size_t seq = 0;
        auto collectForTarget = [&](uint64_t handle, uint8_t kindBit, const std::vector<ReflectMarkEntry>& marks) {
            for (size_t mi = 0; mi < marks.size(); ++mi) {
                if (!marks[mi].isRuntime) continue;
                for (const auto& pe : prepared) {
                    if ((pe.targetMask & kindBit) != 0 && pe.markKebab == marks[mi].kebabName) {
                        items.push_back(BootSortable{
                            .entry = RuntimeBootstrapEntry{
                                .funcIdx = pe.funcIdx,
                                .targetHandle = handle,
                                .markIndex = static_cast<uint32_t>(mi)
                            },
                            .procOrder = pe.procOrder,
                            .markOrder = pe.markOrder,
                            .seq = seq++
                        });
                    }
                }
            }
        };

        for (size_t ti = 0; ti < module_.reflectTypes.size(); ++ti) {
            const auto& rt = module_.reflectTypes[ti];
            if (rt.kind != 0 || rt.isPrimitive) continue;
            collectForTarget(static_cast<uint64_t>(ti + 1), 1u, rt.marks);
            for (const uint32_t fIdx : rt.fieldIndices) {
                if (fIdx < module_.reflectFields.size()) {
                    const uint64_t fH = (1ULL << 48) | static_cast<uint64_t>(fIdx + 1);
                    collectForTarget(fH, 2u, module_.reflectFields[fIdx].marks);
                }
            }
            for (const uint32_t mIdx : rt.methodIndices) {
                if (mIdx < module_.reflectMethods.size()) {
                    const uint64_t mH = (2ULL << 48) | static_cast<uint64_t>(mIdx + 1);
                    const auto& rm = module_.reflectMethods[mIdx];
                    collectForTarget(mH, 4u, rm.marks);
                    for (const uint32_t pIdx : rm.paramIndices) {
                        if (pIdx < module_.reflectParams.size()) {
                            const uint64_t pH = (3ULL << 48) | static_cast<uint64_t>(pIdx + 1);
                            collectForTarget(pH, 8u, module_.reflectParams[pIdx].marks);
                        }
                    }
                }
            }
        }

        std::stable_sort(items.begin(), items.end(), [](const BootSortable& a, const BootSortable& b) {
            if (a.procOrder != b.procOrder) return a.procOrder < b.procOrder;
            if (a.markOrder != b.markOrder) return a.markOrder < b.markOrder;
            return a.seq < b.seq;
        });
        module_.runtimeBootstrap.reserve(items.size());
        for (const auto& it : items) {
            module_.runtimeBootstrap.push_back(it.entry);
        }
    }

    (void)BytecodeOptimizer::optimize(module_);

    {
        std::unordered_set<uint16_t> userRoots;
        for (const frontend::Program* up : programs) {
            if (!up) continue;
            for (const auto& d : up->declarations) {
                if (const auto* cd = std::get_if<frontend::ClassDecl>(&d->node)) {
                    if (const sema::ClassSymbol* sym = sema_->findClassByDecl(cd)) {
                        for (const auto& m : sym->methods) {
                            if (auto fit = sigToFuncIdx_.find(&m); fit != sigToFuncIdx_.end()) {
                                userRoots.insert(fit->second);
                            }
                        }
                        if (auto lit = layouts_.find(sym->typeId); lit != layouts_.end()) {
                            if (lit->second.defaultCtorFuncIdx) userRoots.insert(*lit->second.defaultCtorFuncIdx);
                            if (lit->second.destroyFuncIdx) userRoots.insert(*lit->second.destroyFuncIdx);
                        }
                    }
                }
            }
        }
        if (module_.initFuncIdx) userRoots.insert(*module_.initFuncIdx);
        for (const auto& rb : module_.runtimeBootstrap) userRoots.insert(rb.funcIdx);

        bool hasHttpController = false;
        for (const auto& rt : module_.reflectTypes) {
            for (const auto& mk : rt.marks) {
                if (mk.kebabName == "controller") { hasHttpController = true; break; }
            }
            if (hasHttpController) break;
        }
        if (!sema_->userUsesReflection && !hasHttpController && module_.runtimeBootstrap.empty()) {
            std::unordered_set<uint16_t> reachable = userRoots;
            std::vector<uint16_t> work(userRoots.begin(), userRoots.end());
            auto markClassReachable = [&](uint16_t clsIdx) {
                if (clsIdx >= module_.classes.size()) return;
                const auto& cm = module_.classes[clsIdx];
                if (cm.zeroArgCtorFuncIdx < module_.functions.size() && reachable.insert(cm.zeroArgCtorFuncIdx).second) {
                    work.push_back(cm.zeroArgCtorFuncIdx);
                }
                for (const uint16_t vf : cm.vtable) {
                    if (vf < module_.functions.size() && reachable.insert(vf).second) {
                        work.push_back(vf);
                    }
                }
            };
            while (!work.empty()) {
                const uint16_t fi = work.back();
                work.pop_back();
                if (fi >= module_.functions.size()) continue;
                const auto& code = module_.functions[fi].code;
                for (size_t ip = 0; ip < code.size(); ++ip) {
                    const uint32_t inst = code[ip];
                    const OpCode op = decodeOp(inst);
                    if (op == OpCode::Call) {
                        const uint16_t callee = decodeBx(inst);
                        if (callee < module_.functions.size() && reachable.insert(callee).second) {
                            work.push_back(callee);
                        }
                    } else if (op == OpCode::NewObjSafe || op == OpCode::NewObjOwned || op == OpCode::NewObjArena) {
                        markClassReachable(decodeBx(inst));
                    } else if (op == OpCode::CallVirtual) {
                        const uint16_t vslot = decodeBx(inst);
                        for (const auto& cm : module_.classes) {
                            if (vslot < cm.vtable.size() && cm.vtable[vslot] < module_.functions.size()) {
                                if (reachable.insert(cm.vtable[vslot]).second) work.push_back(cm.vtable[vslot]);
                            }
                        }
                    } else if (op == OpCode::HostCall && decodeBx(inst) == static_cast<uint16_t>(HostFuncId::AsyncSpawn)) {
                        for (size_t back = (ip > 4 ? ip - 4 : 0); back < ip; ++back) {
                            const OpCode bop = decodeOp(code[back]);
                            if (bop == OpCode::LoadI16) {
                                const int16_t iv = decodeSBx(code[back]);
                                if (iv >= 0 && static_cast<size_t>(iv) < module_.functions.size() &&
                                    reachable.insert(static_cast<uint16_t>(iv)).second) {
                                    work.push_back(static_cast<uint16_t>(iv));
                                }
                            }
                        }
                    }
                }
            }

            const uint32_t stubRet = encodeABC(OpCode::Ret, 0, 0);
            for (size_t fi = 0; fi < module_.functions.size(); ++fi) {
                if (!reachable.contains(static_cast<uint16_t>(fi))) {
                    auto& fn = module_.functions[fi];
                    fn.code = {stubRet};
                    fn.lines = {0};
                    fn.refRegSlots.clear();
                    fn.unionRegSlots.clear();
                    fn.exceptionHandlers.clear();
                    fn.maxRegs = std::max<uint8_t>(1, fn.paramSlots);
                }
            }
            module_.reflectTypes.clear();
            module_.reflectFields.clear();
            module_.reflectMethods.clear();
            module_.reflectParams.clear();
        }
    }

    return CompileResult{
        .module = std::move(module_),
        .errors = std::move(errors_)
    };
}

namespace {

uint8_t encodeAccessOrd(std::string_view acc) noexcept {
    if (acc == "private")           return 1;
    if (acc == "protected")         return 2;
    if (acc == "package-protected") return 3;
    if (acc == "project-protected") return 4;
    if (acc == "api-protected")     return 5;
    return 0;
}

uint8_t encodeMemColorOrd(sema::MemoryColor c) noexcept {
    switch (c) {
        case sema::MemoryColor::Value:      return 0;
        case sema::MemoryColor::Safe:       return 1;
        case sema::MemoryColor::Scoped:     return 2;
        case sema::MemoryColor::Manual:     return 3;
        case sema::MemoryColor::Arena:      return 4;
        case sema::MemoryColor::BorrowLink: return 5;
    }
    return 1;
}

uint8_t encodeParamModeOrd(sema::ParamMode m) noexcept {
    switch (m) {
        case sema::ParamMode::Value:      return 0;
        case sema::ParamMode::Safe:       return 1;
        case sema::ParamMode::MoveScoped: return 2;
        case sema::ParamMode::Manual:     return 3;
        case sema::ParamMode::BorrowLink: return 5;
        case sema::ParamMode::Copy:       return 1;
    }
    return 1;
}

int32_t computeReflectSizeBytes(const sema::TypeRegistry& types,
                                const sema::ClassSymbol* sym,
                                std::optional<uint16_t> layoutSlots,
                                sema::TypeID tid) noexcept {
    if (sym && sym->isPacked) return static_cast<int32_t>(sym->packedByteSize);
    if (layoutSlots) return static_cast<int32_t>(*layoutSlots) * 8;
    switch (tid) {
        case sema::kNoneType: return 0;
        case sema::kByteType:
        case sema::kUbyteType:
        case sema::kBoolType: return 1;
        case sema::kShortType:
        case sema::kUshortType: return 2;
        case sema::kIntType:
        case sema::kUintType:
        case sema::kFloatType: return 4;
        case sema::kLongType:
        case sema::kUlongType:
        case sema::kDoubleType: return 8;
        case sema::kStringType: return 24;
        default: break;
    }
    const sema::TypeInfo& info = types.get(tid);
    if (info.kind == sema::TypeKind::BitInt) {
        return static_cast<int32_t>((info.bitWidth + 7u) / 8u);
    }
    return 8;
}

}

uint32_t Compiler::getOrRegisterReflectType(sema::TypeID tid) {
    if (tid == sema::kErrorType) return 0;
    if (auto it = reflectTypeMap_.find(tid); it != reflectTypeMap_.end()) {
        return it->second;
    }

    module_.reflectTypes.emplace_back();
    const uint32_t handle = static_cast<uint32_t>(module_.reflectTypes.size());
    reflectTypeMap_.emplace(tid, handle);

    const sema::TypeInfo& info = sema_->types.get(tid);
    ReflectTypeEntry rt;
    rt.name = info.name;

    const sema::ClassSymbol* sym = sema_->findClassByType(tid);
    if (sym) {
        rt.fqn = sym->fqn;
        rt.namespaceName = sym->namespaceName;
        rt.access = encodeAccessOrd(sym->accessModifier);
        rt.isFrame = sym->isFrame;
        rt.isContract = sym->isContract;
        rt.isEnum = sym->isEnum;
        rt.isSealed = sym->isSealed;
        rt.isAbstract = sym->isAbstract;
        rt.isPacked = sym->isPacked;
        rt.isLock = sym->isLock;
        rt.isNoGc = sym->isNoGc;
    } else {
        rt.fqn = info.name;
    }

    if (const ClassLayout* lay = findLayout(tid)) {
        rt.classIdx = lay->classIdx;
    }

    switch (info.kind) {
        case sema::TypeKind::Primitive:
            rt.kind = 0;
            rt.isPrimitive = true;
            break;
        case sema::TypeKind::Frame:
            rt.kind = 0;
            if (tid == sema::kStringType) rt.isPrimitive = true;
            break;
        case sema::TypeKind::Nullable:
            rt.kind = 1;
            rt.innerTypeIdx = getOrRegisterReflectType(info.inner);
            break;
        case sema::TypeKind::Array:
            rt.kind = 2;
            rt.innerTypeIdx = getOrRegisterReflectType(info.inner);
            break;
        case sema::TypeKind::Exceptional:
            rt.kind = 3;
            rt.innerTypeIdx = getOrRegisterReflectType(info.inner);
            break;
        case sema::TypeKind::Exact:
            rt.kind = 4;
            rt.innerTypeIdx = getOrRegisterReflectType(info.inner);
            break;
        case sema::TypeKind::Union:
            rt.kind = 5;
            for (const sema::TypeID e : info.elements) {
                rt.elementTypeIndices.push_back(getOrRegisterReflectType(e));
            }
            break;
        case sema::TypeKind::Tuple:
            rt.kind = 6;
            for (const sema::TypeID e : info.elements) {
                rt.elementTypeIndices.push_back(getOrRegisterReflectType(e));
            }
            break;
        case sema::TypeKind::BitInt:
            rt.kind = 7;
            rt.bitWidth = info.bitWidth;
            rt.isSigned = info.isSigned;
            break;
        case sema::TypeKind::Phased:
            rt.kind = 8;
            rt.innerTypeIdx = getOrRegisterReflectType(info.inner);
            if (const sema::ClassSymbol* baseSym = sema_->findClassByType(info.inner)) {
                for (size_t i = 0; i < baseSym->phases.size(); ++i) {
                    if ((info.phaseMask & (1u << static_cast<uint32_t>(i))) != 0) {
                        rt.phaseNames.emplace_back(baseSym->phases[i]);
                    }
                }
            }
            break;
        default:
            rt.kind = 0;
            break;
    }

    const ClassLayout* layPtr = findLayout(tid);
    rt.sizeOfBytes = computeReflectSizeBytes(sema_->types, sym, layPtr ? std::optional<uint16_t>(layPtr->totalSlots) : std::nullopt, tid);
    module_.reflectTypes[handle - 1] = std::move(rt);
    return handle;
}

void Compiler::populateRuntimeReflection(const std::vector<const frontend::Program*>& programs) {
    const sema::TypeID prims[] = {
        sema::kNoneType, sema::kIntType, sema::kLongType, sema::kShortType, sema::kByteType,
        sema::kUintType, sema::kUlongType, sema::kUshortType, sema::kUbyteType,
        sema::kFloatType, sema::kDoubleType, sema::kBoolType, sema::kStringType, sema::kAnyType
    };
    for (const sema::TypeID pt : prims) {
        (void)getOrRegisterReflectType(pt);
    }

    std::vector<const sema::ClassSymbol*> allSyms;
    std::unordered_set<const sema::ClassSymbol*> seen;
    for (const frontend::Program* prog : programs) {
        if (!prog) continue;
        for (const auto& decl : prog->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || !clsDecl->genericParams.empty() || clsDecl->isMarkProcessor || clsDecl->isProps) continue;
            if (const sema::ClassSymbol* sym = sema_->findClassByDecl(clsDecl)) {
                if (seen.insert(sym).second) allSyms.push_back(sym);
            }
        }
    }
    for (const sema::ClassSymbol* genSym : sema_->generatedClasses) {
        if (genSym && seen.insert(genSym).second) allSyms.push_back(genSym);
    }

    auto findMarkClassIdx = [&](std::string_view kebabName) -> std::pair<uint16_t, uint32_t> {
        for (const auto& [fqn, csym] : sema_->classes) {
            if (!csym.isMark || !csym.decl) continue;
            if (sema::pascalToKebab(csym.decl->name) == kebabName) {
                uint16_t clsIdx = 0xFFFFu;
                if (const ClassLayout* lay = findLayout(csym.typeId)) clsIdx = lay->classIdx;
                return {clsIdx, getOrRegisterReflectType(csym.typeId)};
            }
        }
        return {0xFFFFu, 0u};
    };

    auto buildMarks = [&](const std::vector<std::string>& applied,
                          const std::vector<const frontend::Mark*>& asts) -> std::vector<ReflectMarkEntry> {
        std::vector<ReflectMarkEntry> out;
        for (size_t i = 0; i < applied.size(); ++i) {
            ReflectMarkEntry rme;
            rme.kebabName = applied[i];

            const frontend::Mark* ast = (i < asts.size()) ? asts[i] : nullptr;
            const sema::ClassSymbol* markSym = nullptr;
            if (ast) {
                if (auto rit = sema_->resolvedMarks.find(ast); rit != sema_->resolvedMarks.end() && rit->second) {
                    const std::string clsFqn = rit->second->namespaceName.empty()
                        ? rit->second->className
                        : (rit->second->namespaceName + "." + rit->second->className);
                    if (auto cit = sema_->classes.find(clsFqn); cit != sema_->classes.end() && cit->second.isMark) {
                        markSym = &cit->second;
                    }
                }
            }
            if (markSym) {
                uint16_t clsIdx = 0xFFFFu;
                if (const ClassLayout* lay = findLayout(markSym->typeId)) clsIdx = lay->classIdx;
                rme.markClassIdx = clsIdx;
                rme.markTypeIdx = getOrRegisterReflectType(markSym->typeId);
            } else {
                auto [mClsIdx, mTypeIdx] = findMarkClassIdx(applied[i]);
                rme.markClassIdx = mClsIdx;
                rme.markTypeIdx = mTypeIdx;
                for (const auto& [fqn, csym] : sema_->classes) {
                    if (csym.isMark && csym.decl && sema::pascalToKebab(csym.decl->name) == applied[i]) {
                        markSym = &csym;
                        break;
                    }
                }
            }
            if (markSym && markSym->decl) {
                rme.isRuntime = markSym->isRuntimeMark;
                if (rme.isRuntime) {
                    const auto& fDecls = markSym->decl->fields;
                    std::vector<const frontend::Expr*> bound(fDecls.size(), nullptr);
                    if (ast) {
                        for (size_t ai = 0; ai < ast->args.size(); ++ai) {
                            size_t fIdx = ai;
                            if (ast->args[ai].name) {
                                for (size_t f = 0; f < fDecls.size(); ++f) {
                                    if (fDecls[f].name == *ast->args[ai].name) { fIdx = f; break; }
                                }
                            }
                            if (fIdx < bound.size()) bound[fIdx] = ast->args[ai].value.get();
                        }
                    }
                    const ClassLayout* mLay = findLayout(markSym->typeId);
                    for (size_t f = 0; f < fDecls.size(); ++f) {
                        const frontend::Expr* valExpr = bound[f] ? bound[f] : fDecls[f].initializer.get();
                        if (!valExpr) continue;
                        uint16_t slotOff = static_cast<uint16_t>(f);
                        sema::TypeID ft = sema::kIntType;
                        if (mLay) {
                            if (auto fl = mLay->fields.find(fDecls[f].name); fl != mLay->fields.end()) {
                                slotOff = fl->second.slotOffset;
                                ft = fl->second.type;
                            }
                        }
                        ReflectMarkFieldVal fv;
                        fv.slotOffset = slotOff;
                        if (const auto iv = tryEvalConstInt(*valExpr)) {
                            fv.kind = 0;
                            fv.rawVal = static_cast<uint64_t>(*iv);
                            rme.fields.push_back(std::move(fv));
                        } else if (const auto bv = tryEvalConstBool(*valExpr)) {
                            fv.kind = 0;
                            fv.rawVal = *bv ? 1u : 0u;
                            rme.fields.push_back(std::move(fv));
                        } else if (const auto dv = tryEvalConstDouble(*valExpr)) {
                            fv.kind = 1;
                            std::memcpy(&fv.rawVal, &(*dv), sizeof(double));
                            rme.fields.push_back(std::move(fv));
                        } else if (const auto* lit = std::get_if<frontend::LiteralExpr>(&valExpr->node);
                                   lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            fv.kind = 2;
                            std::string_view raw = lit->value;
                            if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
                                raw = raw.substr(1, raw.size() - 2);
                            }
                            fv.strVal = std::string(raw);
                            rme.fields.push_back(std::move(fv));
                        } else if (ft == sema::kStringType) {
                            fv.kind = 2;
                            rme.fields.push_back(std::move(fv));
                        } else if (const auto* arrLit = std::get_if<frontend::ArrayLiteralExpr>(&valExpr->node)) {
                            fv.kind = 4;
                            fv.rawVal = static_cast<uint64_t>(arrLit->elements.size());
                            std::string joined;
                            for (size_t ei = 0; ei < arrLit->elements.size(); ++ei) {
                                if (ei > 0) joined.push_back('\n');
                                if (const auto* slit = std::get_if<frontend::LiteralExpr>(&arrLit->elements[ei]->node);
                                    slit && slit->kind == frontend::TokenKind::StringLiteral) {
                                    std::string_view raw = slit->value;
                                    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
                                        raw = raw.substr(1, raw.size() - 2);
                                    }
                                    joined.append(raw);
                                }
                            }
                            fv.strVal = std::move(joined);
                            rme.fields.push_back(std::move(fv));
                        }
                    }
                }
            }
            out.push_back(std::move(rme));
        }
        return out;
    };

    for (const sema::ClassSymbol* sym : allSyms) {
        const uint32_t ownerIdx = getOrRegisterReflectType(sym->typeId);
        if (ownerIdx == 0) continue;

        std::vector<uint32_t> parentIndices;
        std::vector<uint32_t> contractIndices;
        for (const sema::TypeID baseTid : sym->bases) {
            const uint32_t bIdx = getOrRegisterReflectType(baseTid);
            if (bIdx == 0) continue;
            const sema::ClassSymbol* bSym = sema_->findClassByType(baseTid);
            if (bSym && bSym->isContract) contractIndices.push_back(bIdx);
            else parentIndices.push_back(bIdx);
        }

        std::vector<uint32_t> fieldIndices;
        for (const std::string_view fn : sym->fieldOrder) {
            auto fit = sym->fields.find(fn);
            if (fit == sym->fields.end()) continue;
            const auto& f = fit->second;
            ReflectFieldEntry rf;
            rf.name = std::string(f.name);
            rf.ownerTypeIdx = ownerIdx;
            rf.typeIdx = getOrRegisterReflectType(f.type);
            rf.typeName = sema_->types.get(f.type).name;
            rf.access = encodeAccessOrd(f.accessModifier);
            rf.memoryColor = f.memoryColor
                ? encodeMemColorOrd(*f.memoryColor)
                : (sema_->types.isValueType(f.type) ? 0u : 1u);
            rf.isLock = f.isLock;
            rf.isEmbody = f.isEmbody;
            rf.isClassManage = f.isClassManage;
            rf.isChain = f.isChain;
            rf.hasInitializer = (f.decl && f.decl->initializer != nullptr);
            if (f.isClassManage) {
                if (const ClassLayout* cl = findLayout(sym->typeId)) {
                    if (auto sfit = cl->staticFieldSlots.find(fn); sfit != cl->staticFieldSlots.end()) {
                        rf.slotOffset = sfit->second;
                    }
                }
            } else if (const FieldLayout* fl = findFieldLayout(sym->typeId, fn)) {
                rf.slotOffset = fl->slotOffset;
            }
            rf.marks = buildMarks(f.appliedMarks, f.appliedMarkAsts);
            fieldIndices.push_back(static_cast<uint32_t>(module_.reflectFields.size()));
            module_.reflectFields.push_back(std::move(rf));
        }

        std::vector<uint32_t> methodIndices;
        std::vector<uint32_t> ctorIndices;
        for (const auto& m : sym->methods) {
            ReflectMethodEntry rm;
            rm.name = std::string(m.name);
            rm.ownerTypeIdx = ownerIdx;
            rm.returnTypeIdx = getOrRegisterReflectType(m.returnType);
            rm.returnTypeName = sema_->types.get(m.returnType).name;
            rm.access = encodeAccessOrd(m.accessModifier);
            rm.unifier = std::string(m.unifier);
            rm.isLock = m.isLock;
            rm.isEmbody = m.isEmbody;
            rm.isClassManage = m.isClassManage;
            rm.isNoGc = m.isNoGc;
            rm.isAsync = (m.decl && m.decl->isAsync);
            rm.isLazy = m.isLazy;
            rm.isConstructor = (m.decl && m.decl->isConstructor);
            rm.isDestructor = (m.decl && m.decl->isDestructor);
            if (auto fit = sigToFuncIdx_.find(&m); fit != sigToFuncIdx_.end()) {
                rm.funcIdx = fit->second;
                if (rm.isConstructor && rm.funcIdx != 0xFFFFu) {
                    if (auto lit = layouts_.find(sym->typeId);
                        lit != layouts_.end() && lit->second.classIdx < module_.classes.size()) {
                        module_.classes[lit->second.classIdx].ctorFuncIndices.push_back(rm.funcIdx);
                    }
                }
            }
            if (!m.isClassManage && !rm.isConstructor && !rm.isDestructor) {
                rm.vtableSlot = module_.getOrCreateVtableSlot(vtableKey(m));
            }
            rm.marks = buildMarks(m.appliedMarks, m.appliedMarkAsts);

            for (const auto& p : m.params) {
                ReflectParamEntry rp;
                rp.name = std::string(p.name);
                rp.typeIdx = getOrRegisterReflectType(p.type);
                rp.typeName = sema_->types.get(p.type).name;
                rp.memoryColor = encodeParamModeOrd(p.mode);
                rp.isLock = p.isLock;
                rp.isLink = (p.mode == sema::ParamMode::BorrowLink);
                rp.isProvided = p.isProvided;
                rp.hasDefault = p.hasDefault;
                rp.marks = buildMarks(p.appliedMarks, p.appliedMarkAsts);
                rm.paramIndices.push_back(static_cast<uint32_t>(module_.reflectParams.size()));
                module_.reflectParams.push_back(std::move(rp));
            }

            const uint32_t rmIdx = static_cast<uint32_t>(module_.reflectMethods.size());
            module_.reflectMethods.push_back(std::move(rm));
            if (rm.isConstructor) ctorIndices.push_back(rmIdx);
            methodIndices.push_back(rmIdx);
        }

        auto typeMarks = buildMarks(sym->appliedMarks, sym->appliedMarkAsts);
        auto& rt = module_.reflectTypes[ownerIdx - 1];
        rt.parentTypeIndices = std::move(parentIndices);
        rt.contractTypeIndices = std::move(contractIndices);
        rt.fieldIndices = std::move(fieldIndices);
        rt.methodIndices = std::move(methodIndices);
        rt.constructorIndices = std::move(ctorIndices);
        rt.marks = std::move(typeMarks);
    }
}

CompileResult Compiler::compileProcessors(const std::vector<const frontend::Program*>& programs,
                                          const sema::SemaContext& sema) {
    sema_ = &sema;
    module_ = BytecodeModule{};
    errors_.clear();
    sigToFuncIdx_.clear();
    layouts_.clear();
    lazyMethodSlots_.clear();
    reflectTypeMap_.clear();
    isProcessorCompile_ = true;

    compileMarkLayouts(programs);

    std::vector<const frontend::Program*> enumProgs;
    bool hasCoreEnums = false;
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || !clsDecl->isEnum) continue;
            const sema::ClassSymbol* sym = sema_->findClassByDecl(clsDecl);
            if (!sym || sym->namespaceName != "kinet.core" || layouts_.contains(sym->typeId)) continue;
            hasCoreEnums = true;
            if (std::find(enumProgs.begin(), enumProgs.end(), program) == enumProgs.end()) {
                enumProgs.push_back(program);
            }
            const auto clsIdx = static_cast<uint16_t>(module_.classes.size());
            ClassMetadata meta{.name = std::string(clsDecl->name), .typeId = sym->typeId, .totalSlots = static_cast<uint16_t>(1 + kStringSlots)};
            meta.stringFieldOffsets.push_back(1);
            ClassLayout layout{.classIdx = clsIdx, .totalSlots = meta.totalSlots};
            layout.fields.emplace("ordinal", FieldLayout{.slotOffset = 0, .slots = 1, .type = sema::kIntType, .decl = nullptr});
            layout.fields.emplace("name", FieldLayout{.slotOffset = 1, .slots = kStringSlots, .type = sema::kStringType, .decl = nullptr});
            for (const auto& entry : clsDecl->enumEntries) {
                const uint16_t gSlot = module_.globalSlots++;
                module_.globalRefSlots.push_back(gSlot);
                layout.enumEntrySlots.emplace(entry.name, gSlot);
            }
            if (clsDecl->name == "Access") {
                if (auto it = layout.enumEntrySlots.find("PUBLIC"); it != layout.enumEntrySlots.end()) {
                    module_.accessEnumGlobalBase = it->second;
                }
            } else if (clsDecl->name == "MemoryColor") {
                if (auto it = layout.enumEntrySlots.find("VALUE"); it != layout.enumEntrySlots.end()) {
                    module_.memoryColorEnumGlobalBase = it->second;
                }
            } else if (clsDecl->name == "DeferKind") {
                if (auto it = layout.enumEntrySlots.find("ALWAYS"); it != layout.enumEntrySlots.end()) {
                    module_.deferKindEnumGlobalBase = it->second;
                }
            }
            module_.classes.push_back(std::move(meta));
            layouts_.emplace(sym->typeId, std::move(layout));
        }
    }

    if (hasCoreEnums) {
        const auto initIdx = static_cast<uint16_t>(module_.functions.size());
        module_.funcIndex.emplace("$module_init", initIdx);
        FunctionChunk initFn;
        initFn.name = "$module_init";
        module_.functions.push_back(std::move(initFn));
        module_.initFuncIdx = initIdx;
        compileEnumInit(enumProgs, initIdx);
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || !clsDecl->isMarkProcessor) continue;
            const sema::ClassSymbol* cls = sema_->findClassByDecl(clsDecl);
            if (!cls) continue;

            for (const auto& sig : cls->methods) {
                if (!sig.decl || sig.isEmbody || sig.name == "runtimeExecute") continue;
                const auto idx = static_cast<uint16_t>(module_.functions.size());
                std::string name = mangleMethod(clsDecl->name, sig);
                if (module_.funcIndex.contains(name)) {
                    name += "#" + std::to_string(idx);
                }
                module_.funcIndex.emplace(name, idx);
                sigToFuncIdx_.emplace(&sig, idx);

                FunctionChunk fn;
                fn.name = std::move(name);
                fn.returnSlots = slotWidth(sig.returnType);
                module_.functions.push_back(std::move(fn));
            }
        }
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || !clsDecl->isMarkProcessor) continue;
            const sema::ClassSymbol* cls = sema_->findClassByDecl(clsDecl);
            if (!cls) continue;

            for (const auto& sig : cls->methods) {
                if (auto fit = sigToFuncIdx_.find(&sig); fit != sigToFuncIdx_.end()) {
                    compileMethod(*cls, sig, fit->second);
                }
            }
        }
    }

    return CompileResult{
        .module = std::move(module_),
        .errors = std::move(errors_)
    };
}

void Compiler::populateVtables(const std::vector<const frontend::Program*>& programs) {
    auto collectClsVtable = [&](const sema::ClassSymbol* cls) {
        if (!cls || !cls->decl || cls->isMark || cls->isMarkProcessor || cls->decl->isProps || isHandleClass(cls->decl->name)) return;
        for (const auto& sig : cls->methods) {
            if (!sig.decl || sig.isClassManage || sig.decl->isConstructor || sig.decl->isDestructor) continue;
            if (sig.overrideQualifier.has_value()) continue;
            (void)module_.getOrCreateVtableSlot(vtableKey(sig));
        }
    };
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl) continue;
            collectClsVtable(sema_->findClassByDecl(clsDecl));
        }
    }
    for (const sema::ClassSymbol* genCls : sema_->generatedClasses) {
        collectClsVtable(genCls);
    }

    auto populateClsVtable = [&](const sema::ClassSymbol* cls) {
        if (!cls || !cls->decl || cls->isMark || cls->isMarkProcessor || cls->decl->isProps || isHandleClass(cls->decl->name)) return;
        const frontend::ClassDecl* clsDecl = cls->decl;
        auto lit = layouts_.find(cls->typeId);
        if (lit == layouts_.end()) return;
        ClassLayout& lay = lit->second;
        auto& vt = module_.classes[lay.classIdx].vtable;
        vt.assign(module_.nextVtableSlot, 0xFFFFu);

        auto setVtableEntry = [&](const sema::MethodSig& sig, uint16_t fnIdx, sema::TypeID ownerTid) {
            auto putKey = [&](const std::string& key) {
                const uint16_t slot = module_.getOrCreateVtableSlot(key);
                if (slot >= vt.size()) vt.resize(slot + 1, 0xFFFFu);
                vt[slot] = fnIdx;
            };
            const std::string baseKey = vtableKey(sig);
            putKey(baseKey);
            const std::string selfKey = vtableKeyWithParamSubst(sig, cls->typeId, sema::kSelfType);
            if (selfKey != baseKey) putKey(selfKey);
            const std::string concreteKey = vtableKeyWithParamSubst(sig, sema::kSelfType, cls->typeId);
            if (concreteKey != baseKey) putKey(concreteKey);
            if (ownerTid != sema::kErrorType && ownerTid != cls->typeId) {
                const std::string ownerSelfKey = vtableKeyWithParamSubst(sig, ownerTid, sema::kSelfType);
                if (ownerSelfKey != baseKey) putKey(ownerSelfKey);
            }
        };

        auto fillFromBase = [&](auto&& self, const sema::ClassSymbol& baseSym, uint8_t baseOffset) -> void {
            for (const sema::TypeID pb : baseSym.bases) {
                if (const sema::ClassSymbol* pSym = sema_->findClassByType(pb)) {
                    if (!pSym->isTemplate) {
                        uint8_t subOff = pSym->isContract ? 0 : baseOffset;
                        if (!pSym->isContract) {
                            if (const ClassLayout* bLay = findLayout(baseSym.typeId)) {
                                if (auto oit = bLay->baseFieldOffsets.find(pb); oit != bLay->baseFieldOffsets.end()) {
                                    subOff = static_cast<uint8_t>(baseOffset + oit->second);
                                }
                            }
                        }
                        self(self, *pSym, subOff);
                    }
                }
            }
            for (const auto& sig : baseSym.methods) {
                if (!sig.decl || sig.isEmbody || sig.isClassManage ||
                    sig.decl->isConstructor || sig.decl->isDestructor || sig.overrideQualifier) continue;
                if (baseOffset == 0) {
                    if (auto fit = sigToFuncIdx_.find(&sig); fit != sigToFuncIdx_.end()) {
                        setVtableEntry(sig, fit->second, baseSym.typeId);
                    }
                } else {
                    const auto specIdx = static_cast<uint16_t>(module_.functions.size());
                    std::string specName = std::string(clsDecl->name) + "::" +
                                           std::string(baseSym.decl->name) + "$" + std::string(sig.name);
                    if (module_.funcIndex.contains(specName)) specName += "#" + std::to_string(specIdx);
                    module_.funcIndex.emplace(specName, specIdx);
                    FunctionChunk fn;
                    fn.name = std::move(specName);
                    fn.returnSlots = slotWidth(sig.returnType);
                    module_.functions.push_back(std::move(fn));
                    compileMethod(baseSym, sig, specIdx, baseOffset);
                    setVtableEntry(sig, specIdx, baseSym.typeId);
                }
            }
        };

        for (const sema::TypeID bTid : cls->bases) {
            if (const sema::ClassSymbol* bSym = sema_->findClassByType(bTid)) {
                if (bSym->isContract && !bSym->isTemplate) {
                    fillFromBase(fillFromBase, *bSym, 0);
                }
            }
        }
        for (const sema::TypeID bTid : cls->bases) {
            if (const sema::ClassSymbol* bSym = sema_->findClassByType(bTid)) {
                if (!bSym->isContract && !bSym->isTemplate) {
                    uint8_t bOff = 0;
                    if (auto oit = lay.baseFieldOffsets.find(bTid); oit != lay.baseFieldOffsets.end()) {
                        bOff = oit->second;
                    }
                    fillFromBase(fillFromBase, *bSym, bOff);
                }
            }
        }

        for (const auto& sig : cls->methods) {
            if (!sig.decl || sig.isEmbody || sig.isClassManage ||
                sig.decl->isConstructor || sig.decl->isDestructor || sig.overrideQualifier) continue;
            if (auto fit = sigToFuncIdx_.find(&sig); fit != sigToFuncIdx_.end()) {
                setVtableEntry(sig, fit->second, cls->typeId);
            }
        }
    };
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl) continue;
            populateClsVtable(sema_->findClassByDecl(clsDecl));
        }
    }
    for (const sema::ClassSymbol* genCls : sema_->generatedClasses) {
        populateClsVtable(genCls);
    }

    const uint16_t toStringSlot = module_.getOrCreateVtableSlot("toString^0#");
    const auto defaultToStrIdx = static_cast<uint16_t>(module_.functions.size());
    FunctionChunk defaultToStrFn;
    defaultToStrFn.name = "__kinet_default_toString";
    defaultToStrFn.paramSlots = 1;
    defaultToStrFn.returnSlots = kStringSlots;
    defaultToStrFn.maxRegs = kStringSlots;
    defaultToStrFn.code.push_back(encodeABx(OpCode::HostCall, 0, static_cast<uint16_t>(HostFuncId::ObjectDefaultToString)));
    defaultToStrFn.lines.push_back(0);
    defaultToStrFn.code.push_back(encodeABC(OpCode::Ret, 0, kStringSlots));
    defaultToStrFn.lines.push_back(0);
    module_.funcIndex.emplace(defaultToStrFn.name, defaultToStrIdx);
    module_.functions.push_back(std::move(defaultToStrFn));
    for (ClassMetadata& cm : module_.classes) {
        if (cm.vtable.size() <= toStringSlot) {
            cm.vtable.resize(toStringSlot + 1, 0xFFFFu);
        }
        if (cm.vtable[toStringSlot] == 0xFFFFu) {
            cm.vtable[toStringSlot] = defaultToStrIdx;
        }
    }
}

void Compiler::emitFieldInitializers(const ClassLayout& layout) {
    for (const auto& fl : layout.orderedFields) {
        if (!fl.decl || !fl.decl->initializer) continue;
        const uint8_t savedTop = regTop_;
        const uint32_t line = fl.decl->initializer->span.line;
        const auto* fCls = sema_->findClassByType(fl.type);
        const bool fieldOwned =
            (fl.decl->memoryColor == frontend::TokenKind::KwScoped ||
             fl.decl->memoryColor == frontend::TokenKind::KwManual) ||
            (fCls && (fCls->classMemoryColor == sema::MemoryColor::Scoped ||
                      fCls->classMemoryColor == sema::MemoryColor::Manual));
        const uint8_t valReg = compileExpr(*fl.decl->initializer, std::nullopt, fl.type, fieldOwned);
        const uint8_t actualOff = static_cast<uint8_t>(fl.slotOffset + thisFieldOffset_);
        if (fl.bitFieldIdx >= 0) {
            emit(encodeABC(OpCode::SetBits, 0, valReg, static_cast<uint8_t>(fl.bitFieldIdx)), line);
        } else if (sema_->types.unwrapExact(fl.type) == sema::kStringType ||
                   (sema_->types.get(fl.type).kind == sema::TypeKind::Nullable && sema_->types.get(fl.type).inner == sema::kStringType) ||
                   (sema_->types.get(fl.type).kind == sema::TypeKind::NonNull && sema_->types.get(fl.type).inner == sema::kStringType)) {
            emit(encodeABC(OpCode::SetFieldStr, 0, valReg, actualOff), line);
            if (valReg >= savedTop) emit(encodeABC(OpCode::StrFree, valReg), line);
        } else {
            emit(encodeABC(OpCode::SetField, 0, valReg, actualOff), line);
        }
        regTop_ = savedTop;
    }
}

void Compiler::compileDefaultConstructor(const sema::ClassSymbol& cls,
                                         const ClassLayout& layout,
                                         uint16_t funcIdx) {
    currentClass_ = &cls;
    currentMethod_ = nullptr;
    chunk_ = &module_.functions[funcIdx];
    chunk_->isNoGc = cls.isNoGc;
    hasThisReg_ = true;
    regTop_ = 0;
    scopes_.clear();
    deferScopes_.clear();
    loops_.clear();
    activeAfters_.clear();
    narrowedUnionRegs_.clear();

    pushScope();
    (void)declareLocal("this", cls.typeId, false);
    chunk_->paramSlots = 1;

    emitFieldInitializers(layout);
    popScope(0);
    emit(encodeABC(OpCode::Ret, 0, 0), 0);

    currentClass_ = nullptr;
    chunk_ = nullptr;
    hasThisReg_ = false;
}

void Compiler::compileDestroyWrapper(const sema::ClassSymbol& cls,
                                     const ClassLayout& layout,
                                     uint16_t funcIdx) {
    currentClass_ = &cls;
    currentMethod_ = nullptr;
    chunk_ = &module_.functions[funcIdx];
    chunk_->isNoGc = cls.isNoGc;
    hasThisReg_ = true;
    regTop_ = 0;
    scopes_.clear();
    deferScopes_.clear();
    loops_.clear();
    activeAfters_.clear();

    pushScope();
    (void)declareLocal("this", cls.typeId, false);
    chunk_->paramSlots = 1;

    const bool isThread = isThreadClassOrSubclass(cls);
    if (isThread) {
        const uint8_t savedTop = regTop_;
        const uint8_t cBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, cBase, 0), 0);
        emit(encodeABx(OpCode::HostCall, cBase, static_cast<uint16_t>(HostFuncId::ThreadJoin)), 0);
        regTop_ = savedTop;
    }

    if (layout.userDtorFuncIdx) {
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, 0), 0);
        emit(encodeABx(OpCode::Call, callBase, *layout.userDtorFuncIdx), 0);
        regTop_ = savedTop;
    }

    for (auto it = layout.scopedFields.rbegin(); it != layout.scopedFields.rend(); ++it) {
        const uint8_t savedTop = regTop_;
        const uint8_t fReg = allocRegs(1);
        emit(encodeABC(OpCode::GetField, fReg, 0, it->slotOffset), 0);
        emitDestroyAndFree(fReg, it->type, 0);
        const uint8_t nullReg = allocRegs(1);
        emit(encodeABC(OpCode::LoadNull, nullReg), 0);
        emit(encodeABC(OpCode::SetField, 0, nullReg, it->slotOffset), 0);
        regTop_ = savedTop;
    }

    if (isThread) {
        const uint8_t savedTop = regTop_;
        const uint8_t cBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, cBase, 0), 0);
        emit(encodeABx(OpCode::HostCall, cBase, static_cast<uint16_t>(HostFuncId::ThreadFree)), 0);
        regTop_ = savedTop;
    }
    if (cls.namespaceName == "kinet.core" && cls.decl && cls.decl->name == "ThreadPool") {
        const uint8_t savedTop = regTop_;
        const uint8_t cBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, cBase, 0), 0);
        emit(encodeABx(OpCode::HostCall, cBase, static_cast<uint16_t>(HostFuncId::ThreadPoolFree)), 0);
        regTop_ = savedTop;
    }
    if (cls.namespaceName == "kinet.core" && cls.decl && cls.decl->name == "MutexLock") {
        const uint8_t savedTop = regTop_;
        const uint8_t cBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, cBase, 0), 0);
        emit(encodeABx(OpCode::HostCall, cBase, static_cast<uint16_t>(HostFuncId::MutexFree)), 0);
        regTop_ = savedTop;
    }
    if (cls.namespaceName == "kinet.io" && cls.decl) {
        std::optional<HostFuncId> ioFree;
        if (cls.decl->name == "File") ioFree = HostFuncId::FileFree;
        else if (cls.decl->name == "FileReader") ioFree = HostFuncId::FileReaderClose;
        else if (cls.decl->name == "FileWriter") ioFree = HostFuncId::FileWriterClose;
        else if (cls.decl->name == "PrintWriter") ioFree = HostFuncId::PrintWriterClose;
        else if (cls.decl->name == "Scanner") ioFree = HostFuncId::ScannerClose;
        if (ioFree) {
            const uint8_t savedTop = regTop_;
            const uint8_t cBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, cBase, 0), 0);
            emit(encodeABx(OpCode::HostCall, cBase, static_cast<uint16_t>(*ioFree)), 0);
            regTop_ = savedTop;
        }
    }
    if (cls.namespaceName == "kinet.db" && cls.decl) {
        std::optional<HostFuncId> dbFree;
        if (cls.decl->name == "Connection") dbFree = HostFuncId::DbConnClose;
        else if (cls.decl->name == "PreparedStatement") dbFree = HostFuncId::DbStmtClose;
        else if (cls.decl->name == "ResultSet") dbFree = HostFuncId::DbResultClose;
        else if (cls.decl->name == "Transaction") dbFree = HostFuncId::DbTxClose;
        if (dbFree) {
            const uint8_t savedTop = regTop_;
            const uint8_t cBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, cBase, 0), 0);
            emit(encodeABx(OpCode::HostCall, cBase, static_cast<uint16_t>(*dbFree)), 0);
            regTop_ = savedTop;
        }
    }

    if (cls.namespaceName == "kinet.net.http" && cls.decl) {
        std::optional<HostFuncId> httpFree;
        if (cls.decl->name == "HttpClient") httpFree = HostFuncId::HttpClientClose;
        else if (cls.decl->name == "HttpResponse") httpFree = HostFuncId::HttpResponseFree;
        else if (cls.decl->name == "HttpServer") httpFree = HostFuncId::HttpServerStop;
        else if (cls.decl->name == "HttpContext") httpFree = HostFuncId::HttpContextFree;
        if (httpFree) {
            const uint8_t savedTop = regTop_;
            const uint8_t cBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, cBase, 0), 0);
            emit(encodeABx(OpCode::HostCall, cBase, static_cast<uint16_t>(*httpFree)), 0);
            regTop_ = savedTop;
        }
    }

    popScope(0);
    emit(encodeABC(OpCode::Ret, 0, 0), 0);

    currentClass_ = nullptr;
    chunk_ = nullptr;
    hasThisReg_ = false;
}

void Compiler::emitDestroyAndFree(uint8_t objReg, sema::TypeID objType, uint32_t line) {
    if (const ClassLayout* lay = findLayout(objType); lay && lay->destroyFuncIdx) {
        const size_t skipNull = emitJump(OpCode::JmpIfFalse, objReg, line);
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, objReg), line);
        emit(encodeABx(OpCode::Call, callBase, *lay->destroyFuncIdx), line);
        regTop_ = savedTop;
        patchJump(skipNull, chunk_->code.size());
    }
    emit(encodeABC(OpCode::FreeObj, objReg), line);
}

void Compiler::emitFrameClone(uint8_t dstReg, uint8_t srcReg, sema::TypeID frameType, bool allocOwned, uint32_t line) {
    const ClassLayout* lay = findLayout(frameType);
    if (!lay) {
        if (dstReg != srcReg) emit(encodeABC(OpCode::Mov, dstReg, srcReg), line);
        return;
    }
    const uint8_t savedTop = regTop_;
    const uint8_t srcSaved = (dstReg == srcReg) ? allocRegs(1) : srcReg;
    if (dstReg == srcReg) {
        emit(encodeABC(OpCode::Mov, srcSaved, srcReg), line);
    }
    const uint8_t objReg = allocRegs(1);
    const OpCode newOp = (arenaDepth_ > 0) ? OpCode::NewObjArena
                        : (allocOwned ? OpCode::NewObjOwned : OpCode::NewObjSafe);
    emit(encodeABx(newOp, objReg, lay->classIdx), line);
    const size_t skipNull = emitJump(OpCode::JmpIfFalse, srcSaved, line);
    for (const auto& f : lay->orderedFields) {
        if (f.bitFieldIdx >= 0) {
            const uint8_t tmp = allocRegs(1);
            emit(encodeABC(OpCode::GetBits, tmp, srcSaved, static_cast<uint8_t>(f.bitFieldIdx)), line);
            emit(encodeABC(OpCode::SetBits, objReg, tmp, static_cast<uint8_t>(f.bitFieldIdx)), line);
        } else if (f.type == sema::kStringType) {
            const uint8_t tmp = allocRegs(kStringSlots);
            emit(encodeABC(OpCode::GetFieldStr, tmp, srcSaved, f.slotOffset), line);
            emit(encodeABC(OpCode::SetFieldStr, objReg, tmp, f.slotOffset), line);
            emit(encodeABC(OpCode::StrFree, tmp), line);
        } else if (const sema::ClassSymbol* fCls = sema_->findClassByType(f.type); fCls && fCls->isFrame) {
            const uint8_t subSrc = allocRegs(1);
            const uint8_t subDst = allocRegs(1);
            emit(encodeABC(OpCode::GetField, subSrc, srcSaved, f.slotOffset), line);
            emitFrameClone(subDst, subSrc, f.type, allocOwned, line);
            emit(encodeABC(OpCode::SetField, objReg, subDst, f.slotOffset), line);
        } else {
            for (uint8_t s = 0; s < f.slots; ++s) {
                const uint8_t tmp = allocRegs(1);
                emit(encodeABC(OpCode::GetField, tmp, srcSaved, static_cast<uint8_t>(f.slotOffset + s)), line);
                emit(encodeABC(OpCode::SetField, objReg, tmp, static_cast<uint8_t>(f.slotOffset + s)), line);
            }
        }
    }
    patchJump(skipNull, chunk_->code.size());
    if (dstReg != objReg) {
        emit(encodeABC(OpCode::Mov, dstReg, objReg), line);
    }
    regTop_ = savedTop;
}

void Compiler::compileEnumInit(const std::vector<const frontend::Program*>& programs, uint16_t funcIdx) {
    currentClass_ = nullptr;
    currentMethod_ = nullptr;
    chunk_ = &module_.functions[funcIdx];
    hasThisReg_ = false;
    regTop_ = 0;
    scopes_.clear();
    deferScopes_.clear();
    loops_.clear();
    activeAfters_.clear();
    pushScope();

    auto initStaticAndEnum = [&](const sema::ClassSymbol* cls) {
        if (!cls || !cls->decl) return;
        const ClassLayout* layout = findLayout(cls->typeId);
        if (layout && !layout->staticFieldSlots.empty()) {
            for (const std::string_view fname : cls->fieldOrder) {
                auto sit = layout->staticFieldSlots.find(fname);
                auto fit = cls->fields.find(fname);
                if (sit == layout->staticFieldSlots.end() || fit == cls->fields.end()) continue;
                if (fit->second.decl && fit->second.decl->initializer) {
                    const uint8_t savedTop = regTop_;
                    const uint32_t line = fit->second.decl->initializer->span.line;
                    const uint8_t valReg = compileExpr(*fit->second.decl->initializer, std::nullopt, fit->second.type, false);
                    emitSetGlobal(valReg, sit->second, std::max<uint8_t>(1, slotWidth(fit->second.type)), line);
                    regTop_ = savedTop;
                }
            }
        }
        for (const auto& sig : cls->methods) {
            if (sig.decl && sig.decl->isConstructor && sig.isClassManage && sig.params.empty()) {
                if (auto fit = sigToFuncIdx_.find(&sig); fit != sigToFuncIdx_.end()) {
                    const uint8_t savedTop = regTop_;
                    const uint8_t callBase = allocRegs(1);
                    emit(encodeABx(OpCode::Call, callBase, fit->second), 0);
                    regTop_ = savedTop;
                }
            }
        }
    };
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || clsDecl->isMark || clsDecl->isMarkProcessor || clsDecl->isProps) continue;
            initStaticAndEnum(sema_->findClassByDecl(clsDecl));
        }
    }
    for (const sema::ClassSymbol* genCls : sema_->generatedClasses) {
        initStaticAndEnum(genCls);
    }

    auto initEnumCls = [&](const sema::ClassSymbol* cls) {
        if (!cls || !cls->decl || !cls->decl->isEnum) return;
        if (cls->namespaceName == "kinet.core" && !includeCoreEnums_) return;
        const auto* clsDecl = cls->decl;
        const ClassLayout* layout = findLayout(cls->typeId);
        if (!layout) return;

        for (size_t ord = 0; ord < clsDecl->enumEntries.size(); ++ord) {
            const auto& entry = clsDecl->enumEntries[ord];
            const uint32_t line = entry.span.line;
            const uint8_t savedTop = regTop_;

            const sema::MethodSig* ctorSig = nullptr;
            if (auto eit = sema_->resolvedEnumEntries.find(&entry); eit != sema_->resolvedEnumEntries.end()) {
                ctorSig = eit->second;
            }

            uint8_t paramSlots = 1;
            if (ctorSig) {
                for (const auto& p : ctorSig->params) {
                    paramSlots = static_cast<uint8_t>(paramSlots + slotWidth(p.type));
                }
            }

            const uint8_t callBase = allocRegs(paramSlots);
            emit(encodeABx(OpCode::NewObjSafe, callBase, layout->classIdx), line);

            const uint8_t afterCallBase = regTop_;
            const uint8_t ordReg = allocRegs(1);
            emitIntConst(ordReg, static_cast<int64_t>(ord), line);
            emit(encodeABC(OpCode::SetField, callBase, ordReg, 0), line);

            const uint8_t nameReg = allocRegs(kStringSlots);
            const uint16_t nameK = module_.constants.addString(std::string(entry.name));
            emit(encodeABx(OpCode::LoadKStr, nameReg, nameK), line);
            emit(encodeABC(OpCode::SetFieldStr, callBase, nameReg, 1), line);
            regTop_ = afterCallBase;

            if (ctorSig) {
                if (auto fit = sigToFuncIdx_.find(ctorSig); fit != sigToFuncIdx_.end()) {
                    std::vector<const frontend::Expr*> ordered(ctorSig->params.size(), nullptr);
                    for (size_t i = 0; i < entry.args.size(); ++i) {
                        size_t pIdx = i;
                        if (entry.args[i].name) {
                            for (size_t p = 0; p < ctorSig->params.size(); ++p) {
                                if (ctorSig->params[p].name == *entry.args[i].name) { pIdx = p; break; }
                            }
                        }
                        if (pIdx < ordered.size() && !isDefaultPlaceholder(*entry.args[i].value)) {
                            ordered[pIdx] = entry.args[i].value.get();
                        }
                    }

                    uint8_t cursor = static_cast<uint8_t>(callBase + 1);
                    for (size_t p = 0; p < ctorSig->params.size(); ++p) {
                        const frontend::Expr* argExpr = ordered[p]
                            ? ordered[p]
                            : (ctorSig->params[p].defaultValueExpr
                                ? ctorSig->params[p].defaultValueExpr
                                : (ctorSig->decl && p < ctorSig->decl->params.size() ? ctorSig->decl->params[p].defaultValue.get() : nullptr));
                        const uint8_t w = slotWidth(ctorSig->params[p].type);
                        if (argExpr) {
                            const uint8_t r = compileExpr(*argExpr, cursor, ctorSig->params[p].type, false);
                            if (r != cursor) {
                                if (ctorSig->params[p].type == sema::kStringType) {
                                    emit(encodeABC(OpCode::StrClone, cursor, r), line);
                                } else {
                                    emit(encodeABC(OpCode::MovN, cursor, r, w), line);
                                }
                            }
                        }
                        cursor = static_cast<uint8_t>(cursor + w);
                    }
                    emit(encodeABx(OpCode::Call, callBase, fit->second), line);
                }
            } else if (layout->defaultCtorFuncIdx) {
                emit(encodeABx(OpCode::Call, callBase, *layout->defaultCtorFuncIdx), line);
            }

            if (auto sit = layout->enumEntrySlots.find(entry.name); sit != layout->enumEntrySlots.end()) {
                emit(encodeABx(OpCode::SetGlobal, callBase, sit->second), line);
            }
            regTop_ = savedTop;
        }
    };
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        for (const auto& decl : program->declarations) {
            const auto* clsDecl = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!clsDecl || !clsDecl->isEnum) continue;
            initEnumCls(sema_->findClassByDecl(clsDecl));
        }
    }
    for (const sema::ClassSymbol* genCls : sema_->generatedClasses) {
        initEnumCls(genCls);
    }

    popScope(0);
    emit(encodeABC(OpCode::Ret, 0, 0), 0);
    chunk_ = nullptr;
}

void Compiler::compileMethod(const sema::ClassSymbol& cls, const sema::MethodSig& sig, uint16_t funcIdx, uint8_t thisFieldOffset) {
    currentClass_ = &cls;
    currentMethod_ = &sig;
    chunk_ = &module_.functions[funcIdx];
    chunk_->isNoGc = sig.isNoGc;
    const bool isExtMethod = (sig.extensionTargetTypeId != sema::kErrorType);
    hasThisReg_ = !sig.isClassManage || isExtMethod;
    if ((sig.name == "main" || sig.name == "startProgram") && sig.params.size() == 1) {
        const sema::TypeID pTid = sema_->types.unwrapExact(sig.params[0].type);
        const sema::TypeInfo& pInfo = sema_->types.get(pTid);
        if (pInfo.kind == sema::TypeKind::Array &&
            sema_->types.unwrapExact(pInfo.inner) == sema::kStringType) {
            chunk_->entryArgSlot = hasThisReg_ ? 1 : 0;
        }
    }
    thisFieldOffset_ = thisFieldOffset;
    arenaDepth_ = 0;
    deferCounterReg_.reset();
    nextDeferOrder_ = 0;
    currentActiveDeferOrder_ = 0;
    scopeDeferBaseOrder_.clear();
    methodUnwindDefers_.clear();
    regTop_ = 0;
    scopes_.clear();
    deferScopes_.clear();
    loops_.clear();
    activeAfters_.clear();

    if (cls.namespaceName == "kinet.core" && cls.decl && cls.decl->name == "MutexLock" &&
        (sig.name == "acquire" || sig.name == "release" || sig.name == "tryAcquire")) {
        chunk_->paramSlots = 1;
        regTop_ = 1;
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, 0), 0);
        const HostFuncId hid = (sig.name == "acquire") ? HostFuncId::MutexAcquire
                             : (sig.name == "release") ? HostFuncId::MutexRelease : HostFuncId::MutexTryAcquire;
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), 0);
        emit(encodeABC(OpCode::Ret, callBase, sig.name == "tryAcquire" ? 1 : 0), 0);
        currentClass_ = nullptr;
        currentMethod_ = nullptr;
        chunk_ = nullptr;
        hasThisReg_ = false;
        return;
    }

    pushScope();

    if (hasThisReg_) {
        (void)declareLocal("this", isExtMethod ? sig.extensionTargetTypeId : cls.typeId, false);
    }

    for (const auto& p : sig.params) {
        const bool paramOwned = (p.mode == sema::ParamMode::MoveScoped) && isHeapRefType(p.type);
        (void)declareLocal(p.name, p.type, paramOwned);
    }
    chunk_->paramSlots = regTop_;

    if (sig.decl->isConstructor && !sig.isClassManage) {
        if (const ClassLayout* layout = findLayout(cls.typeId)) {
            emitFieldInitializers(*layout);
        }
    }

    for (const auto& req : sig.decl->requireExprs) {
        const uint8_t savedTop = regTop_;
        const uint8_t condReg = compileExpr(*req, std::nullopt, sema::kBoolType);
        emit(encodeABC(OpCode::TrapRequire, condReg), req->span.line);
        regTop_ = savedTop;
    }
    for (const frontend::Expr* req : sig.generatedRequires) {
        if (!req) continue;
        const uint8_t savedTop = regTop_;
        const uint8_t condReg = compileExpr(*req, std::nullopt, sema::kBoolType);
        emit(encodeABC(OpCode::TrapRequire, condReg), req->span.line);
        regTop_ = savedTop;
    }

    bool hasUnwindDefer = false;
    for (const frontend::DeferStmt* df : sig.generatedDefers) {
        if (df && (df->kind == frontend::DeferKind::Exception || df->kind == frontend::DeferKind::Always)) {
            hasUnwindDefer = true;
            break;
        }
    }
    if (!hasUnwindDefer && sig.decl->body) {
        auto scanUnwindDefer = [&](auto&& self, const frontend::Stmt& st) -> bool {
            if (const auto* df = std::get_if<frontend::DeferStmt>(&st.node)) {
                return df->kind == frontend::DeferKind::Exception || df->kind == frontend::DeferKind::Always;
            }
            if (const auto* b = std::get_if<frontend::BlockStmt>(&st.node)) {
                for (const auto& s : b->statements) if (s && self(self, *s)) return true;
            } else if (const auto* ifs = std::get_if<frontend::IfStmt>(&st.node)) {
                for (const auto& br : ifs->branches) if (br.body && self(self, *br.body)) return true;
                if (ifs->elseBranch && self(self, *ifs->elseBranch)) return true;
            } else if (const auto* ws = std::get_if<frontend::WhileStmt>(&st.node)) {
                if (ws->body && self(self, *ws->body)) return true;
                if (ws->elseBranch && self(self, *ws->elseBranch)) return true;
                if (ws->afterBranch && self(self, *ws->afterBranch)) return true;
            } else if (const auto* dws = std::get_if<frontend::DoWhileStmt>(&st.node)) {
                if (dws->body && self(self, *dws->body)) return true;
                if (dws->afterBranch && self(self, *dws->afterBranch)) return true;
            } else if (const auto* fs = std::get_if<frontend::ForCStmt>(&st.node)) {
                if (fs->body && self(self, *fs->body)) return true;
                if (fs->elseBranch && self(self, *fs->elseBranch)) return true;
                if (fs->afterBranch && self(self, *fs->afterBranch)) return true;
            } else if (const auto* fis = std::get_if<frontend::ForInStmt>(&st.node)) {
                if (fis->body && self(self, *fis->body)) return true;
                if (fis->elseBranch && self(self, *fis->elseBranch)) return true;
                if (fis->afterBranch && self(self, *fis->afterBranch)) return true;
            } else if (const auto* ts = std::get_if<frontend::TryStmt>(&st.node)) {
                if (ts->body && self(self, *ts->body)) return true;
                for (const auto& c : ts->catches) if (c.body && self(self, *c.body)) return true;
                if (ts->elseBranch && self(self, *ts->elseBranch)) return true;
                if (ts->afterBranch && self(self, *ts->afterBranch)) return true;
            } else if (const auto* ar = std::get_if<frontend::ArenaStmt>(&st.node)) {
                if (ar->body && self(self, *ar->body)) return true;
            }
            return false;
        };
        hasUnwindDefer = scanUnwindDefer(scanUnwindDefer, *sig.decl->body);
    }
    if (hasUnwindDefer) {
        deferCounterReg_ = allocRegs(1);
        emit(encodeAsBx(OpCode::LoadI16, *deferCounterReg_, 0), 0);
    }

    if (cls.isSharedPhase && sig.hasPhaseTransition && hasThisReg_ &&
        sema_->types.get(sig.returnType).kind == sema::TypeKind::Exceptional) {
        uint16_t targetPhase = 0;
        for (uint16_t pi = 0; pi < 32; ++pi) {
            if ((sig.exitPhaseMask & (1u << pi)) != 0) { targetPhase = pi; break; }
        }
        const auto specIdx = static_cast<uint8_t>(module_.phaseSpecs.size());
        module_.phaseSpecs.push_back(PhaseCasSpec{
            .expectedMask = sig.requiredPhaseMask,
            .targetPhase = targetPhase
        });
        const uint8_t okReg = allocRegs(1);
        emit(encodeABC(OpCode::PhaseCas, okReg, 0, specIdx), 0);
        const size_t okJump = emitJump(OpCode::JmpIfTrue, okReg, 0);
        const uint8_t retSlots = chunk_->returnSlots;
        const uint8_t retBase = allocRegs(retSlots);
        for (uint8_t i = 0; i + 1 < retSlots; ++i) {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(retBase + i)), 0);
        }
        if (module_.phaseConflictClassIdx != 0xFFFFu) {
            emit(encodeABx(OpCode::NewObjSafe, static_cast<uint8_t>(retBase + retSlots - 1), module_.phaseConflictClassIdx), 0);
        } else {
            emit(encodeAsBx(OpCode::LoadI16, static_cast<uint8_t>(retBase + retSlots - 1), 1), 0);
        }
        emit(encodeABC(OpCode::Ret, retBase, retSlots), 0);
        patchJump(okJump, chunk_->code.size());
    }

    if (sig.isLazy && chunk_->returnSlots > 0) {
        if (auto lit = lazyMethodSlots_.find(&sig); lit != lazyMethodSlots_.end()) {
            const uint8_t saved = regTop_;
            const uint8_t flagReg = allocRegs(1);
            emit(encodeABx(OpCode::LoadGlobal, flagReg, lit->second.flagGlobal), 0);
            const size_t fastCachedJmp = emitJump(OpCode::JmpIfTrue, flagReg, 0);

            const uint8_t lockReg = allocRegs(1);
            emitIntConst(lockReg, static_cast<int64_t>(lit->second.flagGlobal), 0);
            emit(encodeABx(OpCode::HostCall, lockReg, static_cast<uint16_t>(HostFuncId::OnceLockEnter)), 0);

            emit(encodeABx(OpCode::LoadGlobal, flagReg, lit->second.flagGlobal), 0);
            const size_t computeJmp = emitJump(OpCode::JmpIfFalse, flagReg, 0);

            emitIntConst(lockReg, static_cast<int64_t>(lit->second.flagGlobal), 0);
            emit(encodeABx(OpCode::HostCall, lockReg, static_cast<uint16_t>(HostFuncId::OnceLockExit)), 0);

            patchJump(fastCachedJmp, chunk_->code.size());
            const uint8_t retW = std::max<uint8_t>(1, chunk_->returnSlots);
            const uint8_t valReg = allocRegs(retW);
            emitLoadGlobal(valReg, lit->second.valGlobal, retW, 0);
            emit(encodeABC(OpCode::Ret, valReg, chunk_->returnSlots), 0);
            patchJump(computeJmp, chunk_->code.size());
            regTop_ = saved;
        }
    }

    const uint32_t bodyStartIp = static_cast<uint32_t>(chunk_->code.size());
    for (const frontend::ConstructStmt* cs : sig.generatedConstructs) {
        if (cs) compileConstructStmt(*cs, core::Span{});
    }
    for (const frontend::DeferStmt* df : sig.generatedDefers) {
        if (!df) continue;
        if (!deferScopes_.empty()) deferScopes_.back().push_back(df);
        if (df->kind == frontend::DeferKind::Exception || df->kind == frontend::DeferKind::Always) {
            const uint32_t orderId = ++nextDeferOrder_;
            methodUnwindDefers_.emplace_back(orderId, df);
            if (deferCounterReg_) emitIntConst(*deferCounterReg_, static_cast<int64_t>(orderId), 0);
        }
    }
    for (const frontend::Stmt* pre : sig.generatedPrepends) {
        if (pre) compileStmt(*pre);
    }
    if (!sig.replaceOriginalBody && sig.decl->body) {
        if (const auto* block = std::get_if<frontend::BlockStmt>(&sig.decl->body->node)) {
            for (const auto& stmt : block->statements) {
                compileStmt(*stmt);
            }
        }
    }
    if (chunk_->code.empty() || decodeOp(chunk_->code.back()) != OpCode::Ret) {
        for (const frontend::Stmt* app : sig.generatedAppends) {
            if (app) compileStmt(*app);
        }
        for (const frontend::Expr* ens : sig.generatedEnsures) {
            if (!ens) continue;
            const uint8_t savedTop = regTop_;
            const uint8_t condReg = compileExpr(*ens, std::nullopt, sema::kBoolType);
            emit(encodeABC(OpCode::TrapEnsure, condReg), ens->span.line);
            regTop_ = savedTop;
        }
    }
    const uint32_t bodyEndIp = static_cast<uint32_t>(chunk_->code.size());

    const auto topLocalsForUnwind = scopes_.empty() ? std::vector<LocalVar>{} : scopes_.back();
    const uint8_t unwindBaseRegTop = regTop_;

    if (!scopes_.empty()) {
        for (auto it = deferScopes_.back().rbegin(); it != deferScopes_.back().rend(); ++it) {
            if ((*it)->kind == frontend::DeferKind::Return && (*it)->body) {
                compileStmt(*(*it)->body);
            }
        }
    }
    popScope(sig.decl->body ? sig.decl->body->span.line : 0);

    if (chunk_->code.empty() || decodeOp(chunk_->code.back()) != OpCode::Ret) {
        emit(encodeABC(OpCode::Ret, 0, 0), 0);
    }

    const bool returnsExceptional = (sema_->types.get(sig.returnType).kind == sema::TypeKind::Exceptional);
    const bool needsCleanupOnUnwind = !methodUnwindDefers_.empty() ||
        std::any_of(topLocalsForUnwind.begin(), topLocalsForUnwind.end(), [&](const LocalVar& v) {
            const auto k = sema_->types.get(v.type).kind;
            return v.isOwnedHeap || v.type == sema::kStringType ||
                   k == sema::TypeKind::Tuple || k == sema::TypeKind::Union || k == sema::TypeKind::Exceptional;
        });

    if (bodyEndIp > bodyStartIp && !returnsExceptional && methodUnwindDefers_.empty() && needsCleanupOnUnwind) {
        regTop_ = unwindBaseRegTop;
        std::vector<LocalVar> unwindVars;
        for (const LocalVar& v : topLocalsForUnwind) {
            const auto k = sema_->types.get(v.type).kind;
            const bool needs = v.isOwnedHeap || v.type == sema::kStringType ||
                               k == sema::TypeKind::Tuple || k == sema::TypeKind::Union || k == sema::TypeKind::Exceptional;
            if (needs && v.initIp < bodyEndIp) {
                unwindVars.push_back(v);
            }
        }
        if (!unwindVars.empty()) {
            std::vector<uint32_t> entryIps(unwindVars.size(), 0);
            for (size_t idx = unwindVars.size(); idx > 0; --idx) {
                entryIps[idx - 1] = static_cast<uint32_t>(chunk_->code.size());
                emitLocalCleanup(unwindVars[idx - 1], 0, false);
            }
            emit(encodeABC(OpCode::Rethrow, 0), 0);
            for (size_t i = 0; i < unwindVars.size(); ++i) {
                const uint32_t segStart = std::max(bodyStartIp, unwindVars[i].initIp);
                const uint32_t segEnd = (i + 1 < unwindVars.size()) ? unwindVars[i + 1].initIp : bodyEndIp;
                if (segEnd > segStart) {
                    chunk_->exceptionHandlers.push_back(ExceptionHandler{
                        .tryStart = segStart,
                        .tryEnd = segEnd,
                        .handlerIp = entryIps[i],
                        .errReg = 0,
                        .isUnwind = true
                    });
                }
            }
        }
    } else if (bodyEndIp > bodyStartIp && (needsCleanupOnUnwind || returnsExceptional)) {
        regTop_ = unwindBaseRegTop;
        const uint32_t unwindIp = static_cast<uint32_t>(chunk_->code.size());
        uint8_t retBase = 0;
        uint8_t retSlots = chunk_->returnSlots;
        uint8_t exSlot = 0;
        if (returnsExceptional) {
            retBase = allocRegs(retSlots);
            exSlot = static_cast<uint8_t>(retBase + retSlots - 1);
        }
        chunk_->exceptionHandlers.push_back(ExceptionHandler{
            .tryStart = bodyStartIp,
            .tryEnd = bodyEndIp,
            .handlerIp = unwindIp,
            .errReg = exSlot,
            .isUnwind = !returnsExceptional
        });

        pushScope();
        scopes_.back() = topLocalsForUnwind;

        for (auto it = methodUnwindDefers_.rbegin(); it != methodUnwindDefers_.rend(); ++it) {
            const uint32_t orderId = it->first;
            const frontend::DeferStmt* df = it->second;
            if (!df || !df->body) continue;
            std::optional<size_t> skipJmp;
            if (deferCounterReg_) {
                const uint8_t saved = regTop_;
                const uint8_t ordReg = allocRegs(1);
                const uint8_t cmpReg = allocRegs(1);
                emitIntConst(ordReg, static_cast<int64_t>(orderId), 0);
                emit(encodeABC(OpCode::CmpGeI64, cmpReg, *deferCounterReg_, ordReg), 0);
                skipJmp = emitJump(OpCode::JmpIfFalse, cmpReg, 0);
                regTop_ = saved;
            }
            compileStmt(*df->body);
            if (skipJmp) patchJump(*skipJmp, chunk_->code.size());
        }

        for (auto it = topLocalsForUnwind.rbegin(); it != topLocalsForUnwind.rend(); ++it) {
            emitLocalCleanup(*it, 0, false);
        }
        scopes_.pop_back();
        if (!deferScopes_.empty()) deferScopes_.pop_back();

        if (returnsExceptional) {
            for (uint8_t i = 0; i + 1 < retSlots; ++i) {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(retBase + i)), 0);
            }
            emit(encodeABC(OpCode::Ret, retBase, retSlots), 0);
        } else {
            emit(encodeABC(OpCode::Rethrow, 0), 0);
        }
    }

    currentClass_ = nullptr;
    currentMethod_ = nullptr;
    chunk_ = nullptr;
    hasThisReg_ = false;
    thisFieldOffset_ = 0;
}

void Compiler::compileStmt(const frontend::Stmt& stmt) {
    std::visit(Overloaded{
        [&](const frontend::BlockStmt& s)       { compileBlock(s); },
        [&](const frontend::VarDeclStmt& s)     { compileVarDecl(s, stmt.span); },
        [&](const frontend::ExprStmt& s) {
            const uint8_t savedTop = regTop_;
            const size_t localsBefore = scopes_.empty() ? 0 : scopes_.back().size();
            const bool tempOwned = (currentMethod_ && currentMethod_->isNoGc);
            const uint8_t r = compileExpr(*s.expr, std::nullopt, sema::kErrorType, tempOwned);
            const sema::TypeID t = exprType(*s.expr);
            const bool isAssignExpr = std::holds_alternative<frontend::BinaryExpr>(s.expr->node) &&
                std::get<frontend::BinaryExpr>(s.expr->node).op == frontend::TokenKind::Assign;
            if (r >= savedTop && !isAssignExpr) {
                if (t == sema::kStringType) {
                    emit(encodeABC(OpCode::StrFree, r), stmt.span.line);
                } else if (tempOwned && isHeapRefType(t)) {
                    emitDestroyAndFree(r, t, stmt.span.line);
                }
            }
            const size_t localsAfter = scopes_.empty() ? 0 : scopes_.back().size();
            if (localsAfter == localsBefore) {
                regTop_ = savedTop;
            }
        },
        [&](const frontend::IfStmt& s)          { compileIfStmt(s); },
        [&](const frontend::WhileStmt& s)       { compileWhileStmt(s); },
        [&](const frontend::DoWhileStmt& s)     { compileDoWhileStmt(s); },
        [&](const frontend::ForCStmt& s)        { compileForCStmt(s); },
        [&](const frontend::ForInStmt& s)       { compileForInStmt(s); },
        [&](const frontend::ReturnStmt& s)      { compileReturnStmt(s, stmt.span); },
        [&](const frontend::LoopControlStmt& s) { compileLoopControlStmt(s, stmt.span); },
        [&](const frontend::EnsureStmt& s) {
            const uint8_t savedTop = regTop_;
            const uint8_t condReg = compileExpr(*s.condition, std::nullopt, sema::kBoolType);
            emit(encodeABC(OpCode::TrapEnsure, condReg), s.condition->span.line);
            regTop_ = savedTop;
        },
        [&](const frontend::TryStmt& s)         { compileTryStmt(s); },
        [&](const frontend::DeleteStmt& s) {
            const uint8_t savedTop = regTop_;
            const sema::TypeID t = exprType(*s.target);
            if (const auto* mem = std::get_if<frontend::MemberExpr>(&s.target->node)) {
                const sema::TypeID objType = exprType(*mem->object);
                if (const FieldLayout* fl = findFieldLayout(objType, mem->member)) {
                    const uint8_t objReg = compileExpr(*mem->object);
                    const uint8_t valReg = allocRegs(1);
                    emit(encodeABC(OpCode::GetField, valReg, objReg, fl->slotOffset), stmt.span.line);
                    emitDestroyAndFree(valReg, t, stmt.span.line);
                    const uint8_t nullReg = allocRegs(1);
                    emit(encodeABC(OpCode::LoadNull, nullReg), stmt.span.line);
                    emit(encodeABC(OpCode::SetField, objReg, nullReg, fl->slotOffset), stmt.span.line);
                    regTop_ = savedTop;
                    return;
                }
            } else if (const auto* id = std::get_if<frontend::IdentExpr>(&s.target->node)) {
                if (!findLocal(id->name) && hasThisReg_ && currentClass_) {
                    if (const FieldLayout* fl = findFieldLayout(currentClass_->typeId, id->name)) {
                        const uint8_t valReg = allocRegs(1);
                        emit(encodeABC(OpCode::GetField, valReg, 0, fl->slotOffset), stmt.span.line);
                        emitDestroyAndFree(valReg, t, stmt.span.line);
                        const uint8_t nullReg = allocRegs(1);
                        emit(encodeABC(OpCode::LoadNull, nullReg), stmt.span.line);
                        emit(encodeABC(OpCode::SetField, 0, nullReg, fl->slotOffset), stmt.span.line);
                        regTop_ = savedTop;
                        return;
                    }
                }
            }
            const uint8_t r = compileExpr(*s.target);
            emitDestroyAndFree(r, t, stmt.span.line);
            regTop_ = savedTop;
        },
        [&](const frontend::DeferStmt& s) {
            if (!deferScopes_.empty()) deferScopes_.back().push_back(&s);
            if (s.kind == frontend::DeferKind::Exception || s.kind == frontend::DeferKind::Always) {
                const uint32_t orderId = ++nextDeferOrder_;
                currentActiveDeferOrder_ = orderId;
                methodUnwindDefers_.emplace_back(orderId, &s);
                if (deferCounterReg_) {
                    emitIntConst(*deferCounterReg_, static_cast<int64_t>(orderId), stmt.span.line);
                }
            }
        },
        [&](const frontend::ThatStmt& s) {
            if (!whenStack_.empty()) {
                auto& wctx = whenStack_.back();
                const uint8_t r = compileExpr(*s.value, wctx.dstReg, wctx.resultType, false);
                if (r != wctx.dstReg) {
                    const uint8_t w = std::max<uint8_t>(1, slotWidth(wctx.resultType));
                    if (wctx.resultType == sema::kStringType) {
                        emit(encodeABC(OpCode::StrClone, wctx.dstReg, r), stmt.span.line);
                    } else {
                        emit(encodeABC(OpCode::MovN, wctx.dstReg, r, w), stmt.span.line);
                    }
                }
                if (wctx.endJumps) wctx.endJumps->push_back(emitJump(OpCode::Jmp, 0, stmt.span.line));
            }
        },
        [&](const frontend::WhenStmt& s) {
            const uint8_t savedTop = regTop_;
            (void)compileWhen(*s.subject, s.branches, savedTop, sema::kNoneType, false, stmt.span);
            regTop_ = savedTop;
        },
        [&](const frontend::ConstructStmt& s)   { compileConstructStmt(s, stmt.span); },
        [&](const frontend::TupleUnpackStmt& s) { compileTupleUnpackStmt(s, stmt.span); },
        [&](const frontend::ArenaStmt& s)       { compileArenaStmt(s); },
        [&](const frontend::ProvideStmt& s)     { compileProvideStmt(s); }
    }, stmt.node);
}

void Compiler::compileBlock(const frontend::BlockStmt& block) {
    pushScope();
    const bool isInner = (scopes_.size() > 1);
    const uint32_t tryStart = static_cast<uint32_t>(chunk_->code.size());
    for (const auto& st : block.statements) {
        compileStmt(*st);
    }
    const uint32_t tryEnd = static_cast<uint32_t>(chunk_->code.size());
    if (isInner && tryEnd > tryStart) {
        const auto localsSnap = scopes_.back();
        std::vector<LocalVar> unwindVars;
        for (const LocalVar& v : localsSnap) {
            const auto k = sema_->types.get(v.type).kind;
            const bool needs = v.isOwnedHeap || v.type == sema::kStringType ||
                               k == sema::TypeKind::Tuple || k == sema::TypeKind::Union || k == sema::TypeKind::Exceptional;
            if (needs && v.initIp < tryEnd) {
                unwindVars.push_back(v);
            }
        }
        if (!unwindVars.empty()) {
            const size_t skipHandler = emitJump(OpCode::Jmp, 0, 0);
            std::vector<uint32_t> entryIps(unwindVars.size(), 0);
            for (size_t idx = unwindVars.size(); idx > 0; --idx) {
                entryIps[idx - 1] = static_cast<uint32_t>(chunk_->code.size());
                emitLocalCleanup(unwindVars[idx - 1], 0, true);
            }
            emit(encodeABC(OpCode::Rethrow, 0), 0);
            patchJump(skipHandler, chunk_->code.size());
            for (size_t i = 0; i < unwindVars.size(); ++i) {
                const uint32_t segStart = std::max(tryStart, unwindVars[i].initIp);
                const uint32_t segEnd = (i + 1 < unwindVars.size()) ? unwindVars[i + 1].initIp : tryEnd;
                if (segEnd > segStart) {
                    chunk_->exceptionHandlers.push_back(ExceptionHandler{
                        .tryStart = segStart,
                        .tryEnd = segEnd,
                        .handlerIp = entryIps[i],
                        .errReg = 0,
                        .isUnwind = true,
                        .arenaDepth = static_cast<uint16_t>(arenaDepth_)
                    });
                }
            }
        }
    }
    popScope(0);
}

uint16_t Compiler::getOrCreateCellClass(sema::TypeID valType) {
    if (auto it = cellClassCache_.find(valType); it != cellClassCache_.end()) return it->second;
    const uint16_t clsIdx = static_cast<uint16_t>(module_.classes.size());
    const uint8_t w = std::max<uint8_t>(1, slotWidth(valType));
    ClassMetadata cm;
    cm.name = "$Cell#" + std::to_string(valType);
    cm.totalSlots = w;
    const auto& info = sema_->types.get(valType);
    const bool isStr = (valType == sema::kStringType) ||
                       (info.kind == sema::TypeKind::Nullable && info.inner == sema::kStringType) ||
                       (info.kind == sema::TypeKind::NonNull && info.inner == sema::kStringType);
    if (isStr) {
        cm.stringFieldOffsets.push_back(0);
    } else if (isHeapRefType(valType)) {
        cm.refFieldOffsets.push_back(0);
    }
    module_.classes.push_back(std::move(cm));
    cellClassCache_.emplace(valType, clsIdx);
    return clsIdx;
}

void Compiler::emitCellLoad(uint8_t dst, uint8_t cellReg, sema::TypeID valType, core::Span span) {
    const auto& info = sema_->types.get(valType);
    const bool isStr = (valType == sema::kStringType) ||
                       (info.kind == sema::TypeKind::Nullable && info.inner == sema::kStringType) ||
                       (info.kind == sema::TypeKind::NonNull && info.inner == sema::kStringType);
    if (isStr) {
        emit(encodeABC(OpCode::GetFieldStr, dst, cellReg, 0), span.line);
    } else {
        const uint8_t w = std::max<uint8_t>(1, slotWidth(valType));
        for (uint8_t s = 0; s < w; ++s) {
            emit(encodeABC(OpCode::GetField, static_cast<uint8_t>(dst + s), cellReg, s), span.line);
        }
    }
}

void Compiler::emitCellStore(uint8_t cellReg, sema::TypeID valType, uint8_t valReg, core::Span span) {
    const auto& info = sema_->types.get(valType);
    const bool isStr = (valType == sema::kStringType) ||
                       (info.kind == sema::TypeKind::Nullable && info.inner == sema::kStringType) ||
                       (info.kind == sema::TypeKind::NonNull && info.inner == sema::kStringType);
    if (isStr) {
        emit(encodeABC(OpCode::SetFieldStr, cellReg, valReg, 0), span.line);
    } else {
        const uint8_t w = std::max<uint8_t>(1, slotWidth(valType));
        for (uint8_t s = 0; s < w; ++s) {
            emit(encodeABC(OpCode::SetField, cellReg, static_cast<uint8_t>(valReg + s), s), span.line);
        }
    }
}

void Compiler::emitBitIntNormalize(uint8_t reg, sema::TypeID tid, uint32_t line) {
    if (tid == sema::kErrorType) return;
    const sema::TypeInfo& info = sema_->types.get(sema_->types.unwrapExact(tid));
    if (info.kind != sema::TypeKind::BitInt || info.bitWidth == 0 || info.bitWidth >= 64u) return;
    const uint8_t savedTop = regTop_;
    const uint8_t tmp = allocRegs(1);
    if (info.isSigned) {
        const int64_t sh = static_cast<int64_t>(64u - info.bitWidth);
        emitIntConst(tmp, sh, line);
        emit(encodeABC(OpCode::ShlI64, reg, reg, tmp), line);
        emit(encodeABC(OpCode::ShrI64, reg, reg, tmp), line);
    } else {
        const int64_t mask = static_cast<int64_t>((uint64_t(1) << info.bitWidth) - 1u);
        emitIntConst(tmp, mask, line);
        emit(encodeABC(OpCode::BandI64, reg, reg, tmp), line);
    }
    regTop_ = savedTop;
}

void Compiler::compileVarDecl(const frontend::VarDeclStmt& decl, core::Span span) {
    sema::TypeID varType = decl.initializer ? exprType(*decl.initializer) : sema::kErrorType;
    if (decl.isClassManage) {
        if (decl.type && !decl.type->isArray) {
            if (auto found = sema_->types.lookupByName(decl.type->name)) varType = *found;
        }
        if (varType == sema::kUntypedIntType)   varType = sema::kIntType;
        if (varType == sema::kUntypedFloatType) varType = sema::kDoubleType;
        if (varType == sema::kLoopResultType)   varType = sema::kBoolType;
    if (decl.isLazy && !decl.isClassManage && varType != sema::kErrorType && varType != sema::kNoneType &&
        sema_->types.get(varType).kind != sema::TypeKind::Lazy) {
        varType = const_cast<sema::TypeRegistry&>(sema_->types).getOrCreateLazy(varType);
    }

        const uint16_t flagG = module_.globalSlots++;
        const uint16_t valG  = allocGlobalSlots(varType);
        LocalVar& lv = declareLocal(decl.name, varType, false, false);
        lv.isGlobalStatic = true;
        lv.globalSlot = valG;

        const uint8_t savedTop = regTop_;
        const uint8_t flagReg = allocRegs(1);
        emit(encodeABx(OpCode::LoadGlobal, flagReg, flagG), span.line);
        const size_t skipInit = emitJump(OpCode::JmpIfTrue, flagReg, span.line);
        const uint8_t lockReg = allocRegs(1);
        emitIntConst(lockReg, static_cast<int64_t>(flagG), span.line);
        emit(encodeABx(OpCode::HostCall, lockReg, static_cast<uint16_t>(HostFuncId::OnceLockEnter)), span.line);
        emit(encodeABx(OpCode::LoadGlobal, flagReg, flagG), span.line);
        const size_t skipLocked = emitJump(OpCode::JmpIfTrue, flagReg, span.line);
        if (decl.initializer) {
            const uint8_t initR = compileExpr(*decl.initializer, lv.reg, varType, false);
            if (initR != lv.reg) {
                if (varType == sema::kStringType) emit(encodeABC(OpCode::StrClone, lv.reg, initR), span.line);
                else emit(encodeABC(OpCode::MovN, lv.reg, initR, lv.slots), span.line);
            }
        } else {
            emit(encodeAsBx(OpCode::LoadI16, lv.reg, 0), span.line);
        }
        emitSetGlobal(lv.reg, valG, lv.slots, span.line);
        emit(encodeAsBx(OpCode::LoadI16, flagReg, 1), span.line);
        emit(encodeABx(OpCode::SetGlobal, flagReg, flagG), span.line);
        patchJump(skipLocked, chunk_->code.size());
        emitIntConst(lockReg, static_cast<int64_t>(flagG), span.line);
        emit(encodeABx(OpCode::HostCall, lockReg, static_cast<uint16_t>(HostFuncId::OnceLockExit)), span.line);
        patchJump(skipInit, chunk_->code.size());
        regTop_ = savedTop;
        return;
    }
    if (decl.type && decl.type->isUnion) {
        std::vector<sema::TypeID> uElems;
        for (const auto& ta : decl.type->typeArgs) {
            if (auto f = sema_->types.lookupByName(ta.name)) uElems.push_back(*f);
        }
        if (!uElems.empty()) {
            varType = const_cast<sema::TypeRegistry&>(sema_->types).getOrCreateUnion(std::move(uElems));
        }
    } else if (decl.type && !decl.type->isArray && decl.type->typeArgs.empty()) {
        if (auto found = sema_->types.lookupByName(decl.type->name)) {
            varType = *found;
            if (decl.type->isExceptional) {
                varType = const_cast<sema::TypeRegistry&>(sema_->types).getOrCreateExceptional(varType);
            }
        }
    } else if (decl.type && !decl.type->isExceptional &&
               sema_->types.get(varType).kind == sema::TypeKind::Exceptional) {
        varType = sema_->types.get(varType).inner;
    } else if (decl.type && decl.type->isExceptional &&
               sema_->types.get(varType).kind != sema::TypeKind::Exceptional) {
        varType = const_cast<sema::TypeRegistry&>(sema_->types).getOrCreateExceptional(varType);
    }
    if (varType == sema::kUntypedIntType)   varType = sema::kIntType;
    if (varType == sema::kUntypedFloatType) varType = sema::kDoubleType;
    if (varType == sema::kLoopResultType)   varType = sema::kBoolType;
    if (decl.isLazy && !decl.isClassManage && varType != sema::kErrorType && varType != sema::kNoneType &&
        sema_->types.get(varType).kind != sema::TypeKind::Lazy) {
        varType = const_cast<sema::TypeRegistry&>(sema_->types).getOrCreateLazy(varType);
    }

    const bool isExplicitScoped = decl.memoryColor && *decl.memoryColor == frontend::TokenKind::KwScoped;
    const bool isExplicitManual = decl.memoryColor && *decl.memoryColor == frontend::TokenKind::KwManual;
    const bool isExplicitSafe   = decl.memoryColor && *decl.memoryColor == frontend::TokenKind::KwSafe;
    const bool isNoGcDefault    = !decl.memoryColor && !decl.isLink && currentMethod_ && currentMethod_->isNoGc;

    const sema::TypeInfo& vInfo = sema_->types.get(varType);
    const sema::TypeID effectiveType = (vInfo.kind == sema::TypeKind::Exceptional) ? vInfo.inner : varType;
    const sema::ClassSymbol* clsSym = sema_->findClassByType(effectiveType);
    const bool isScopedClass = clsSym && (clsSym->classMemoryColor == sema::MemoryColor::Scoped || clsSym->isFrame);
    const bool isManualClass = clsSym && (clsSym->classMemoryColor == sema::MemoryColor::Manual);
    const bool inArenaAlloc = (arenaDepth_ > 0) && !isExplicitSafe && !isExplicitScoped && !isExplicitManual;
    const bool isHeapType = isHeapRefType(effectiveType) || (decl.type && decl.type->isArray);
    const bool allocOwned = isHeapType && !inArenaAlloc && (isExplicitScoped || isExplicitManual || isNoGcDefault || isScopedClass || isManualClass) && !isExplicitSafe;
    const bool autoFree   = isHeapType && !inArenaAlloc && (isExplicitScoped || isNoGcDefault || isScopedClass) && !isExplicitManual && !isManualClass && !isExplicitSafe && !decl.isLink;

    const auto vKind = sema_->types.get(varType).kind;
    const bool isConcurrencyHandle =
        !decl.isLink && (vKind == sema::TypeKind::Channel || vKind == sema::TypeKind::Shared || vKind == sema::TypeKind::Incoming);

    const bool isManualVar = isHeapType && (isExplicitManual || isManualClass) && !isExplicitSafe && !decl.isLink;
    const bool isBoxedCapture = !decl.isLock && !decl.isLazy && !decl.isLink && sema_->capturedBoxedVars.contains(&decl);
    if (isBoxedCapture) {
        LocalVar& varRef = declareLocal(decl.name, varType, false, false);
        varRef.isBoxedCell = true;
        varRef.cellClassIdx = getOrCreateCellClass(varType);
        if (chunk_) {
            chunk_->refRegSlots.push_back(varRef.reg);
        }
        emit(encodeABx(OpCode::NewObjSafe, varRef.reg, varRef.cellClassIdx), span.line);
        if (decl.initializer) {
            const uint8_t savedTop = regTop_;
            const uint8_t w = std::max<uint8_t>(1, slotWidth(varType));
            const uint8_t tmp = allocRegs(w);
            const uint8_t initR = compileExpr(*decl.initializer, tmp, varType, false);
            emitCellStore(varRef.reg, varType, initR, span);
            if (varType == sema::kStringType && initR >= savedTop) {
                emit(encodeABC(OpCode::StrFree, initR), span.line);
            }
            regTop_ = savedTop;
        }
        return;
    }
    LocalVar& varRef = declareLocal(decl.name, varType, autoFree, isManualVar);
    varRef.isOwnedConcurrency = isConcurrencyHandle;
    if (decl.initializer && sema_->types.get(varType).kind == sema::TypeKind::Lazy) {
        if (auto rit = sema_->resolvedCalls.find(decl.initializer.get());
            rit != sema_->resolvedCalls.end() && rit->second && rit->second->isLazy) {
            varRef.lazyMethodSig = rit->second;
            return;
        }
        const sema::TypeID innerT = sema_->types.get(varType).inner;
        const uint8_t retW = std::max<uint8_t>(1, slotWidth(innerT));
        const uint16_t flagG = module_.globalSlots++;
        const uint16_t valG = allocGlobalSlots(innerT);
        const uint16_t fnIdx = static_cast<uint16_t>(module_.functions.size());
        std::string fnName = "$lazy_expr#" + std::to_string(fnIdx);
        module_.funcIndex.emplace(fnName, fnIdx);
        FunctionChunk thunk;
        thunk.name = std::move(fnName);
        thunk.returnSlots = retW;
        thunk.isNoGc = currentMethod_ && currentMethod_->isNoGc;
        module_.functions.push_back(std::move(thunk));

        std::vector<LocalVar> caps;
        std::vector<std::pair<uint8_t, uint8_t>> capRegSlots;
        if (hasThisReg_) {
            capRegSlots.emplace_back(uint8_t{0}, uint8_t{1});
        }
        for (const auto& sc : scopes_) {
            for (const LocalVar& lv : sc) {
                if (lv.name == decl.name || lv.name == "this" || lv.isGlobalStatic) continue;
                caps.push_back(lv);
                capRegSlots.emplace_back(lv.reg, std::max<uint8_t>(1, lv.slots));
            }
        }

        const auto savedCls = currentClass_;
        const auto savedMethod = currentMethod_;
        const size_t savedChunkIdx = static_cast<size_t>(chunk_ - module_.functions.data());
        const auto savedHasThis = hasThisReg_;
        const auto savedOff = thisFieldOffset_;
        const auto savedRegTop = regTop_;
        const auto savedScopes = scopes_;
        const auto savedDefers = deferScopes_;
        const auto savedLoops = loops_;
        const auto savedAfters = activeAfters_;
        const auto savedArena = arenaDepth_;
        const auto savedDeferCnt = deferCounterReg_;
        const auto savedNextDefer = nextDeferOrder_;
        const auto savedUnwind = methodUnwindDefers_;

        chunk_ = &module_.functions[fnIdx];
        regTop_ = 0;
        scopes_.clear();
        deferScopes_.clear();
        loops_.clear();
        activeAfters_.clear();
        arenaDepth_ = 0;
        methodUnwindDefers_.clear();
        pushScope();
        if (hasThisReg_) {
            chunk_->paramSlots = 1;
            regTop_ = 1;
        }
        for (const auto& lv : caps) {
            const uint8_t w = std::max<uint8_t>(1, lv.slots);
            chunk_->paramSlots = static_cast<uint8_t>(chunk_->paramSlots + w);
            LocalVar& p = declareLocal(lv.name, lv.type, false);
            p.lazyMethodSig = lv.lazyMethodSig;
            p.lazyExpr = lv.lazyExpr;
        }
        const uint8_t flagReg = allocRegs(1);
        emit(encodeABx(OpCode::LoadGlobal, flagReg, flagG), decl.initializer->span.line);
        const size_t cacheHitJmp = emitJump(OpCode::JmpIfFalse, flagReg, decl.initializer->span.line);
        const uint8_t cachedReg = allocRegs(retW);
        emitLoadGlobal(cachedReg, valG, retW, decl.initializer->span.line);
        emit(encodeABC(OpCode::Ret, cachedReg, retW), decl.initializer->span.line);
        patchJump(cacheHitJmp, chunk_->code.size());

        const uint8_t resReg = compileExpr(*decl.initializer, std::nullopt, innerT);
        const uint8_t oneReg = allocRegs(1);
        emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), decl.initializer->span.line);
        emitSetGlobal(resReg, valG, retW, decl.initializer->span.line);
        emit(encodeABx(OpCode::SetGlobal, oneReg, flagG), decl.initializer->span.line);
        emit(encodeABC(OpCode::Ret, resReg, retW), decl.initializer->span.line);
        popScope(decl.initializer->span.line);
        chunk_->maxRegs = regTop_;

        currentClass_ = savedCls;
        currentMethod_ = savedMethod;
        chunk_ = &module_.functions[savedChunkIdx];
        hasThisReg_ = savedHasThis;
        thisFieldOffset_ = savedOff;
        regTop_ = savedRegTop;
        scopes_ = savedScopes;
        deferScopes_ = savedDefers;
        loops_ = savedLoops;
        activeAfters_ = savedAfters;
        arenaDepth_ = savedArena;
        deferCounterReg_ = savedDeferCnt;
        nextDeferOrder_ = savedNextDefer;
        methodUnwindDefers_ = savedUnwind;

        if (LocalVar* lvPtr = findLocal(decl.name)) {
            lvPtr->lazyExpr = LazyExprInfo{
                .funcIdx = fnIdx,
                .flagGlobal = flagG,
                .valGlobal = valG,
                .captureRegSlots = std::move(capRegSlots)
            };
        }
        return;
    }
    const LocalVar var = varRef;
    const uint8_t savedTop = regTop_;

    if (decl.initializer) {
        const sema::TypeID initT = exprType(*decl.initializer);
        const bool needBox = (sema_->types.get(var.type).kind == sema::TypeKind::Union &&
                              sema_->types.get(initT).kind != sema::TypeKind::Union) ||
                             (sema_->types.get(var.type).kind == sema::TypeKind::Exceptional &&
                              sema_->types.get(initT).kind != sema::TypeKind::Exceptional) ||
                             (sema_->types.get(var.type).kind != sema::TypeKind::Exceptional &&
                              sema_->types.get(initT).kind == sema::TypeKind::Exceptional) ||
                             needsPrimitiveBoxing(var.type, initT);
        const uint8_t srcReg = compileExpr(*decl.initializer, needBox ? std::nullopt : std::optional<uint8_t>(var.reg), var.type, allocOwned);
        const bool isFrameVar = clsSym && clsSym->isFrame;
        if (needBox) {
            emitBoxValueIfNeeded(var.reg, var.type, srcReg, initT, span.line);
        } else if (srcReg != var.reg) {
            if (isFrameVar) {
                emitFrameClone(var.reg, srcReg, var.type, allocOwned, span.line);
            } else if (var.type == sema::kStringType) {
                emit(encodeABC(OpCode::StrClone, var.reg, srcReg), span.line);
            } else if (var.slots == 1) {
                emit(encodeABC(OpCode::Mov, var.reg, srcReg), span.line);
            } else if (var.slots > 1) {
                emit(encodeABC(OpCode::MovN, var.reg, srcReg, var.slots), span.line);
            }
            if ((autoFree || isConcurrencyHandle) && !isFrameVar) {
                if (const auto* rhsIdent = std::get_if<frontend::IdentExpr>(&decl.initializer->node)) {
                    if (LocalVar* rhsVar = findLocal(rhsIdent->name);
                        rhsVar && (rhsVar->isOwnedHeap || rhsVar->isOwnedConcurrency)) {
                        emit(encodeABC(OpCode::LoadNull, rhsVar->reg), span.line);
                    }
                }
            }
        }
        emitBitIntNormalize(var.reg, var.type, span.line);
    } else if (var.type == sema::kDoubleType || var.type == sema::kFloatType) {
        emitFloatConst(var.reg, 0.0, span.line);
    } else if (var.type == sema::kBoolType) {
        emit(encodeABC(OpCode::LoadBool, var.reg, 0), span.line);
    } else if (var.type == sema::kStringType) {
        const uint16_t emptyIdx = module_.constants.addString("");
        emit(encodeABx(OpCode::LoadKStr, var.reg, emptyIdx), span.line);
    } else if (var.slots == 1) {
        emit(encodeAsBx(OpCode::LoadI16, var.reg, 0), span.line);
    }

    if (LocalVar* lv = findLocal(decl.name)) {
        lv->initIp = static_cast<uint32_t>(chunk_->code.size());
    }
    regTop_ = savedTop;
}

void Compiler::compileIfStmt(const frontend::IfStmt& stmt) {
    if (stmt.branches.size() == 1 && !stmt.branches[0].condition->node.valueless_by_exception()) {
        if (const auto cb = tryEvalConstBool(*stmt.branches[0].condition)) {
            if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());
            if (*cb) {
                compileStmt(*stmt.branches[0].body);
            } else if (stmt.elseBranch) {
                compileStmt(*stmt.elseBranch);
            }
            if (stmt.afterBranch) {
                activeAfters_.pop_back();
                compileStmt(*stmt.afterBranch);
            }
            return;
        }
    }

    if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

    std::vector<size_t> endJumps;
    for (const auto& br : stmt.branches) {
        const uint8_t savedTop = regTop_;
        const uint8_t condReg = compileExpr(*br.condition, std::nullopt, sema::kBoolType);
        const size_t skipBranch = emitJump(OpCode::JmpIfFalse, condReg, br.condition->span.line);
        regTop_ = savedTop;

        const frontend::CastExpr* bindingCast = nullptr;
        const frontend::Expr* unwrapped = br.condition.get();
        while (const auto* grp = std::get_if<frontend::GroupingExpr>(&unwrapped->node)) {
            unwrapped = grp->inner.get();
        }
        if (const auto* cast = std::get_if<frontend::CastExpr>(&unwrapped->node); cast && cast->binding) {
            bindingCast = cast;
        }

        if (bindingCast) {
            pushScope();
            sema::TypeID targetType = sema::kErrorType;
            if (auto rit = sema_->resolvedTypePatterns.find(&bindingCast->targetType); rit != sema_->resolvedTypePatterns.end()) {
                targetType = rit->second;
            } else if (auto found = sema_->types.lookupByName(bindingCast->targetType.name)) {
                targetType = *found;
            }
            const LocalVar alias = declareLocal(*bindingCast->binding, targetType, false);
            const sema::TypeID exprT = exprType(*bindingCast->expr);
            const bool isUnionSrc = (sema_->types.get(exprT).kind == sema::TypeKind::Union);
            const uint8_t srcReg = compileExpr(*bindingCast->expr, isUnionSrc ? std::nullopt : std::optional<uint8_t>(alias.reg), targetType, false);
            const uint8_t actualSrc = isUnionSrc ? static_cast<uint8_t>(srcReg + 1) : srcReg;
            if (actualSrc != alias.reg) {
                emit(encodeABC(OpCode::MovN, alias.reg, actualSrc, alias.slots), br.condition->span.line);
            }
            if (const auto* block = std::get_if<frontend::BlockStmt>(&br.body->node)) {
                for (const auto& st : block->statements) compileStmt(*st);
            } else {
                compileStmt(*br.body);
            }
            popScope(br.span.line);
        } else {
            bool pushedUnionNarrow = false;
            if (const auto* cast = std::get_if<frontend::CastExpr>(&unwrapped->node); cast && !cast->binding) {
                if (const auto* id = std::get_if<frontend::IdentExpr>(&cast->expr->node)) {
                    if (LocalVar* lv = findLocal(id->name); lv && sema_->types.get(lv->type).kind == sema::TypeKind::Union) {
                        if (auto found = sema_->types.lookupByName(cast->targetType.name)) {
                            pushScope();
                            narrowedUnionRegs_.back()[id->name] = *found;
                            pushedUnionNarrow = true;
                        }
                    }
                }
            }
            if (pushedUnionNarrow) {
                if (const auto* blk = std::get_if<frontend::BlockStmt>(&br.body->node)) {
                    for (const auto& st : blk->statements) compileStmt(*st);
                } else {
                    compileStmt(*br.body);
                }
                popScope(br.span.line);
            } else {
                compileStmt(*br.body);
            }
        }

        endJumps.push_back(emitJump(OpCode::Jmp, 0, br.span.line));
        patchJump(skipBranch, chunk_->code.size());
    }

    if (stmt.elseBranch) compileStmt(*stmt.elseBranch);

    const size_t afterPos = chunk_->code.size();
    for (const size_t j : endJumps) patchJump(j, afterPos);

    if (stmt.afterBranch) {
        activeAfters_.pop_back();
        compileStmt(*stmt.afterBranch);
    }
}

void Compiler::compileWhileStmt(const frontend::WhileStmt& stmt, std::optional<uint8_t> iterCountReg) {
    const uint8_t ranReg = iterCountReg.value_or(allocRegs(1));
    const uint8_t savedBeforeRan = iterCountReg ? regTop_ : ranReg;
    const uint32_t line = stmt.condition->span.line;

    emit(encodeAsBx(OpCode::LoadI16, ranReg, 0), line);
    const uint8_t oneReg = allocRegs(1);
    emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), line);

    if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

    const size_t loopStart = chunk_->code.size();
    const uint8_t condSaved = regTop_;
    const uint8_t condReg = compileExpr(*stmt.condition, std::nullopt, sema::kBoolType);
    const size_t exitJump = emitJump(OpCode::JmpIfFalse, condReg, line);
    regTop_ = condSaved;

    emit(encodeABC(OpCode::AddI64, ranReg, ranReg, oneReg), line);

    loops_.push_back(LoopContext{
        .scopeDepth = scopes_.size(),
        .afterDepth = activeAfters_.size(),
        .arenaDepth = arenaDepth_,
        .afterStmt = stmt.afterBranch.get()
    });

    compileStmt(*stmt.body);

    const LoopContext loopCtx = std::move(loops_.back());
    loops_.pop_back();

    for (const size_t c : loopCtx.continuePatches) patchJump(c, loopStart);
    const size_t backJmp = emitJump(OpCode::Jmp, 0, line);
    patchJump(backJmp, loopStart);

    patchJump(exitJump, chunk_->code.size());

    if (stmt.elseBranch) {
        const size_t skipElse = emitJump(OpCode::JmpIfTrue, ranReg, line);
        compileStmt(*stmt.elseBranch);
        patchJump(skipElse, chunk_->code.size());
    }

    const size_t breakTarget = chunk_->code.size();
    for (const size_t b : loopCtx.breakPatches) patchJump(b, breakTarget);

    if (stmt.afterBranch) {
        activeAfters_.pop_back();
        compileStmt(*stmt.afterBranch);
    }

    regTop_ = iterCountReg ? oneReg : savedBeforeRan;
}

void Compiler::compileDoWhileStmt(const frontend::DoWhileStmt& stmt, std::optional<uint8_t> iterCountReg) {
    const uint32_t line = stmt.condition->span.line;
    uint8_t oneReg = 0;
    if (iterCountReg) {
        emit(encodeAsBx(OpCode::LoadI16, *iterCountReg, 0), line);
        oneReg = allocRegs(1);
        emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), line);
    }

    if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

    const size_t bodyStart = chunk_->code.size();
    loops_.push_back(LoopContext{
        .scopeDepth = scopes_.size(),
        .afterDepth = activeAfters_.size(),
        .arenaDepth = arenaDepth_,
        .afterStmt = stmt.afterBranch.get()
    });

    if (iterCountReg) emit(encodeABC(OpCode::AddI64, *iterCountReg, *iterCountReg, oneReg), line);
    compileStmt(*stmt.body);

    const LoopContext loopCtx = std::move(loops_.back());
    loops_.pop_back();

    const size_t condPos = chunk_->code.size();
    for (const size_t c : loopCtx.continuePatches) patchJump(c, condPos);

    const uint8_t condSaved = regTop_;
    const uint8_t condReg = compileExpr(*stmt.condition, std::nullopt, sema::kBoolType);
    const size_t backJmp = emitJump(OpCode::JmpIfTrue, condReg, line);
    patchJump(backJmp, bodyStart);
    regTop_ = condSaved;

    const size_t breakTarget = chunk_->code.size();
    for (const size_t b : loopCtx.breakPatches) patchJump(b, breakTarget);

    if (stmt.afterBranch) {
        activeAfters_.pop_back();
        compileStmt(*stmt.afterBranch);
    }
    if (iterCountReg) regTop_ = oneReg;
}

void Compiler::compileForCStmt(const frontend::ForCStmt& stmt, std::optional<uint8_t> iterCountReg) {
    const uint32_t line = stmt.condition->span.line;
    pushScope();
    if (stmt.init) compileStmt(*stmt.init);

    const uint8_t ranReg = iterCountReg.value_or(allocRegs(1));
    emit(encodeAsBx(OpCode::LoadI16, ranReg, 0), line);
    const uint8_t oneReg = allocRegs(1);
    emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), line);

    if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

    const size_t condStart = chunk_->code.size();
    const uint8_t condSaved = regTop_;
    const uint8_t condReg = compileExpr(*stmt.condition, std::nullopt, sema::kBoolType);
    const size_t exitJump = emitJump(OpCode::JmpIfFalse, condReg, line);
    regTop_ = condSaved;

    emit(encodeABC(OpCode::AddI64, ranReg, ranReg, oneReg), line);

    loops_.push_back(LoopContext{
        .scopeDepth = scopes_.size(),
        .afterDepth = activeAfters_.size(),
        .arenaDepth = arenaDepth_,
        .afterStmt = stmt.afterBranch.get()
    });

    compileStmt(*stmt.body);

    const LoopContext loopCtx = std::move(loops_.back());
    loops_.pop_back();

    const size_t stepPos = chunk_->code.size();
    for (const size_t c : loopCtx.continuePatches) patchJump(c, stepPos);
    if (stmt.step) {
        const uint8_t stepSaved = regTop_;
        (void)compileExpr(*stmt.step);
        regTop_ = stepSaved;
    }
    const size_t backJmp = emitJump(OpCode::Jmp, 0, line);
    patchJump(backJmp, condStart);

    patchJump(exitJump, chunk_->code.size());

    if (stmt.elseBranch) {
        const size_t skipElse = emitJump(OpCode::JmpIfTrue, ranReg, line);
        compileStmt(*stmt.elseBranch);
        patchJump(skipElse, chunk_->code.size());
    }

    const size_t breakTarget = chunk_->code.size();
    for (const size_t b : loopCtx.breakPatches) patchJump(b, breakTarget);

    if (stmt.afterBranch) {
        activeAfters_.pop_back();
        compileStmt(*stmt.afterBranch);
    }

    popScope(line);
}

void Compiler::compileForInStmt(const frontend::ForInStmt& stmt, std::optional<uint8_t> iterCountReg) {
    const uint32_t line = stmt.startOrIterable->span.line;

    if (!stmt.rangeEnd) {
        if (auto itPlanIt = sema_->resolvedIterators.find(&stmt); itPlanIt != sema_->resolvedIterators.end()) {
            const auto& plan = itPlanIt->second;
            pushScope();
            const uint8_t colReg = compileExpr(*stmt.startOrIterable);
            uint8_t itReg = colReg;
            if (plan.iteratorMethod) {
                const uint8_t allocIt = allocRegs(1);
                itReg = compileZeroArgCall(*plan.iteratorMethod, colReg, allocIt, stmt.startOrIterable->span, false);
            }

            const uint8_t oneReg = allocRegs(1);
            const uint8_t ranReg = iterCountReg.value_or(allocRegs(1));
            const LocalVar elemVar = declareLocal(stmt.varName, plan.elemType, false);
            emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), line);
            emit(encodeAsBx(OpCode::LoadI16, ranReg, 0), line);

            if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

            const size_t loopStart = chunk_->code.size();
            const uint8_t condSaved = regTop_;
            const uint8_t condTmp = allocRegs(1);
            const uint8_t condReg = compileZeroArgCall(*plan.hasNextMethod, itReg, condTmp, stmt.startOrIterable->span, false);
            const size_t exitJump = emitJump(OpCode::JmpIfFalse, condReg, line);
            regTop_ = condSaved;

            (void)compileZeroArgCall(*plan.nextMethod, itReg, elemVar.reg, stmt.startOrIterable->span, false);
            emit(encodeABC(OpCode::AddI64, ranReg, ranReg, oneReg), line);

            loops_.push_back(LoopContext{
                .scopeDepth = scopes_.size(),
                .afterDepth = activeAfters_.size(),
                .arenaDepth = arenaDepth_,
                .afterStmt = stmt.afterBranch.get()
            });
            compileStmt(*stmt.body);
            const LoopContext loopCtx = std::move(loops_.back());
            loops_.pop_back();

            const size_t stepPos = chunk_->code.size();
            for (const size_t c : loopCtx.continuePatches) patchJump(c, stepPos);
            if (elemVar.type == sema::kStringType) {
                emit(encodeABC(OpCode::StrFree, elemVar.reg), line);
            }
            const size_t backJmp = emitJump(OpCode::Jmp, 0, line);
            patchJump(backJmp, loopStart);

            patchJump(exitJump, chunk_->code.size());
            if (stmt.elseBranch) {
                const size_t skipElse = emitJump(OpCode::JmpIfTrue, ranReg, line);
                compileStmt(*stmt.elseBranch);
                patchJump(skipElse, chunk_->code.size());
            }
            const size_t breakTarget = chunk_->code.size();
            for (const size_t b : loopCtx.breakPatches) patchJump(b, breakTarget);
            if (stmt.afterBranch) {
                activeAfters_.pop_back();
                compileStmt(*stmt.afterBranch);
            }
            if (plan.iteratorMethod) {
                emitDestroyAndFree(itReg, plan.iterObjType, line);
            }
            popScope(line);
            return;
        }

        const sema::TypeID arrType = exprType(*stmt.startOrIterable);
        const sema::TypeInfo& arrInfo = sema_->types.get(arrType);
        if (arrInfo.kind != sema::TypeKind::Array) {
            reportError("Cannot iterate over non-array type", stmt.startOrIterable->span);
            return;
        }

        pushScope();
        const uint8_t evalBase = regTop_;
        const bool tempOwned = (currentMethod_ && currentMethod_->isNoGc);
        const uint8_t arrReg = compileExpr(*stmt.startOrIterable, std::nullopt, arrType, tempOwned);
        const bool freeTempArr = tempOwned && (arrReg >= evalBase);

        const uint8_t lenReg  = allocRegs(1);
        const uint8_t idxReg  = allocRegs(1);
        const uint8_t stepReg = allocRegs(1);
        const uint8_t cmpReg  = allocRegs(1);
        const uint8_t zeroReg = allocRegs(1);
        const uint8_t oneReg  = allocRegs(1);
        const uint8_t ranReg  = iterCountReg.value_or(allocRegs(1));
        const LocalVar elemVar = declareLocal(stmt.varName, arrInfo.inner, false);

        emit(encodeABC(OpCode::ArrLen, lenReg, arrReg), line);
        emit(encodeAsBx(OpCode::LoadI16, zeroReg, 0), line);
        emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), line);
        emit(encodeAsBx(OpCode::LoadI16, ranReg, 0), line);

        if (stmt.step) {
            const uint8_t saved = regTop_;
            const uint8_t sReg = compileExpr(*stmt.step, std::nullopt, sema::kIntType);
            emit(encodeABC(OpCode::Mov, stepReg, sReg), line);
            regTop_ = saved;
        } else {
            emit(encodeAsBx(OpCode::LoadI16, stepReg, 1), line);
        }

        if (stmt.isReverse) {
            emit(encodeABC(OpCode::SubI64, idxReg, lenReg, oneReg), line);
        } else {
            emit(encodeAsBx(OpCode::LoadI16, idxReg, 0), line);
        }

        if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

        const size_t loopStart = chunk_->code.size();
        if (stmt.isReverse) {
            emit(encodeABC(OpCode::CmpGeI64, cmpReg, idxReg, zeroReg), line);
        } else {
            emit(encodeABC(OpCode::CmpLtI64, cmpReg, idxReg, lenReg), line);
        }
        const size_t exitJump = emitJump(OpCode::JmpIfFalse, cmpReg, line);

        emit(encodeABC(OpCode::ArrGet, elemVar.reg, arrReg, idxReg), line);
        emit(encodeABC(OpCode::AddI64, ranReg, ranReg, oneReg), line);

        loops_.push_back(LoopContext{
            .scopeDepth = scopes_.size(),
            .afterDepth = activeAfters_.size(),
        .arenaDepth = arenaDepth_,
            .afterStmt = stmt.afterBranch.get()
        });

        compileStmt(*stmt.body);

        const LoopContext loopCtx = std::move(loops_.back());
        loops_.pop_back();

        const size_t stepPos = chunk_->code.size();
        for (const size_t c : loopCtx.continuePatches) patchJump(c, stepPos);

        if (elemVar.type == sema::kStringType) {
            emit(encodeABC(OpCode::StrFree, elemVar.reg), line);
        }

        emit(encodeABC(stmt.isReverse ? OpCode::SubI64 : OpCode::AddI64, idxReg, idxReg, stepReg), line);
        const size_t backJmp = emitJump(OpCode::Jmp, 0, line);
        patchJump(backJmp, loopStart);

        patchJump(exitJump, chunk_->code.size());

        if (stmt.elseBranch) {
            const size_t skipElse = emitJump(OpCode::JmpIfTrue, ranReg, line);
            compileStmt(*stmt.elseBranch);
            patchJump(skipElse, chunk_->code.size());
        }

        const size_t breakTarget = chunk_->code.size();
        for (const size_t b : loopCtx.breakPatches) patchJump(b, breakTarget);

        if (stmt.afterBranch) {
            activeAfters_.pop_back();
            compileStmt(*stmt.afterBranch);
        }
        if (freeTempArr) emit(encodeABC(OpCode::FreeObj, arrReg), line);

        popScope(line);
        return;
    }

    pushScope();
    const uint8_t iterReg = declareLocal(stmt.varName, sema::kIntType, false).reg;
    const uint8_t endReg  = allocRegs(1);
    const uint8_t stepReg = allocRegs(1);
    const uint8_t cmpReg  = allocRegs(1);
    const uint8_t ranReg  = iterCountReg.value_or(allocRegs(1));
    const uint8_t oneReg  = allocRegs(1);

    const uint8_t evalSaved = regTop_;
    const uint8_t startVal = compileExpr(*stmt.startOrIterable, std::nullopt, sema::kIntType);
    const uint8_t endVal = compileExpr(*stmt.rangeEnd, std::nullopt, sema::kIntType);

    if (stmt.isReverse) {
        if (stmt.isExclusive) {
            emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), line);
            emit(encodeABC(OpCode::SubI64, iterReg, endVal, oneReg), line);
        } else {
            emit(encodeABC(OpCode::Mov, iterReg, endVal), line);
        }
        emit(encodeABC(OpCode::Mov, endReg, startVal), line);
    } else {
        emit(encodeABC(OpCode::Mov, iterReg, startVal), line);
        emit(encodeABC(OpCode::Mov, endReg, endVal), line);
    }

    if (stmt.step) {
        const uint8_t sReg = compileExpr(*stmt.step, std::nullopt, sema::kIntType);
        emit(encodeABC(OpCode::Mov, stepReg, sReg), line);
    } else {
        emit(encodeAsBx(OpCode::LoadI16, stepReg, 1), line);
    }
    regTop_ = evalSaved;

    emit(encodeAsBx(OpCode::LoadI16, ranReg, 0), line);
    emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), line);

    if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

    const size_t loopStart = chunk_->code.size();
    if (stmt.isReverse) {
        emit(encodeABC(OpCode::CmpGeI64, cmpReg, iterReg, endReg), line);
    } else {
        const OpCode cmpOp = stmt.isExclusive ? OpCode::CmpLtI64 : OpCode::CmpLeI64;
        emit(encodeABC(cmpOp, cmpReg, iterReg, endReg), line);
    }
    const size_t exitJump = emitJump(OpCode::JmpIfFalse, cmpReg, line);

    emit(encodeABC(OpCode::AddI64, ranReg, ranReg, oneReg), line);

    loops_.push_back(LoopContext{
        .scopeDepth = scopes_.size(),
        .afterDepth = activeAfters_.size(),
        .arenaDepth = arenaDepth_,
        .afterStmt = stmt.afterBranch.get()
    });

    compileStmt(*stmt.body);

    const LoopContext loopCtx = std::move(loops_.back());
    loops_.pop_back();

    const size_t stepPos = chunk_->code.size();
    for (const size_t c : loopCtx.continuePatches) patchJump(c, stepPos);

    emit(encodeABC(stmt.isReverse ? OpCode::SubI64 : OpCode::AddI64, iterReg, iterReg, stepReg), line);
    const size_t backJmp = emitJump(OpCode::Jmp, 0, line);
    patchJump(backJmp, loopStart);

    patchJump(exitJump, chunk_->code.size());

    if (stmt.elseBranch) {
        const size_t skipElse = emitJump(OpCode::JmpIfTrue, ranReg, line);
        compileStmt(*stmt.elseBranch);
        patchJump(skipElse, chunk_->code.size());
    }

    const size_t breakTarget = chunk_->code.size();
    for (const size_t b : loopCtx.breakPatches) patchJump(b, breakTarget);

    if (stmt.afterBranch) {
        activeAfters_.pop_back();
        compileStmt(*stmt.afterBranch);
    }

    popScope(line);
}

void Compiler::compileReturnStmt(const frontend::ReturnStmt& stmt, core::Span span) {
    const uint8_t retSlots = chunk_->returnSlots;
    uint8_t retBase = 0;

    if (retSlots > 0) {
        retBase = allocRegs(retSlots);
        const sema::TypeID effectiveRetType =
            (currentMethod_ && currentMethod_->isAsync &&
             sema_->types.get(currentMethod_->returnType).kind == sema::TypeKind::Incoming)
                ? sema_->types.get(currentMethod_->returnType).inner
                : (currentMethod_ ? currentMethod_->returnType : sema::kErrorType);
        const bool retOwned = currentMethod_ && currentMethod_->isNoGc && isHeapRefType(effectiveRetType);

        if (stmt.values.size() == 1) {
            const sema::TypeID valT = exprType(*stmt.values[0]);
            if (sema_->arenaEscapeMoves.contains(stmt.values[0].get())) {
                const uint8_t r = compileExpr(*stmt.values[0]);
                emit(encodeABC(OpCode::PromoteArenaObj, retBase, r, retOwned ? 1u : 0u), span.line);
                if (const auto* id = std::get_if<frontend::IdentExpr>(&stmt.values[0]->node)) {
                    if (LocalVar* lv = findLocal(id->name)) emit(encodeABC(OpCode::LoadNull, lv->reg), span.line);
                }
            } else {
                const bool needBox = (sema_->types.get(effectiveRetType).kind == sema::TypeKind::Union &&
                                      sema_->types.get(valT).kind != sema::TypeKind::Union) ||
                                     (sema_->types.get(effectiveRetType).kind == sema::TypeKind::Exceptional &&
                                      sema_->types.get(valT).kind != sema::TypeKind::Exceptional) ||
                                     needsPrimitiveBoxing(effectiveRetType, valT);
                const uint8_t r = compileExpr(*stmt.values[0], needBox ? std::nullopt : std::optional<uint8_t>(retBase), effectiveRetType, retOwned);
                if (needBox) {
                    emitBoxValueIfNeeded(retBase, effectiveRetType, r, valT, span.line);
                    if (const auto* id = std::get_if<frontend::IdentExpr>(&stmt.values[0]->node)) {
                        if (LocalVar* lv = findLocal(id->name); lv && (lv->isOwnedHeap || lv->isOwnedConcurrency)) {
                            emit(encodeABC(OpCode::LoadNull, lv->reg), span.line);
                        }
                    }
                } else if (r != retBase) {
                    if (effectiveRetType == sema::kStringType) {
                        emit(encodeABC(OpCode::StrClone, retBase, r), span.line);
                    } else {
                        emit(encodeABC(OpCode::MovN, retBase, r, retSlots), span.line);
                    }
                    if (const auto* id = std::get_if<frontend::IdentExpr>(&stmt.values[0]->node)) {
                        if (LocalVar* lv = findLocal(id->name); lv && (lv->isOwnedHeap || lv->isOwnedConcurrency)) {
                            emit(encodeABC(OpCode::LoadNull, lv->reg), span.line);
                        }
                    }
                }
            }
        } else {
            const sema::TypeInfo& retInfo = sema_->types.get(effectiveRetType);
            uint8_t cursor = retBase;
            for (size_t i = 0; i < stmt.values.size(); ++i) {
                const sema::TypeID elemType = (retInfo.kind == sema::TypeKind::Tuple && i < retInfo.elements.size())
                    ? retInfo.elements[i]
                    : exprType(*stmt.values[i]);
                const uint8_t w = slotWidth(elemType);
                const uint8_t r = compileExpr(*stmt.values[i], cursor, elemType, retOwned);
                if (r != cursor) {
                    if (elemType == sema::kStringType) {
                        emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                    } else {
                        emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
                    }
                }
                cursor = static_cast<uint8_t>(cursor + w);
            }
        }
    }

    if (currentMethod_ && currentMethod_->isLazy && retSlots > 0) {
        if (auto lit = lazyMethodSlots_.find(currentMethod_); lit != lazyMethodSlots_.end()) {
            const uint8_t oneReg = allocRegs(1);
            emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), span.line);
            emitSetGlobal(retBase, lit->second.valGlobal, retSlots, span.line);
            emit(encodeABx(OpCode::SetGlobal, oneReg, lit->second.flagGlobal), span.line);
            emitIntConst(oneReg, static_cast<int64_t>(lit->second.flagGlobal), span.line);
            emit(encodeABx(OpCode::HostCall, oneReg, static_cast<uint16_t>(HostFuncId::OnceLockExit)), span.line);
        }
    }
    if (currentMethod_) {
        for (const frontend::Stmt* app : currentMethod_->generatedAppends) {
            if (app) compileStmt(*app);
        }
        for (const frontend::Expr* ens : currentMethod_->generatedEnsures) {
            if (!ens) continue;
            const uint8_t savedTop = regTop_;
            const uint8_t condReg = compileExpr(*ens, std::nullopt, sema::kBoolType);
            emit(encodeABC(OpCode::TrapEnsure, condReg), ens->span.line);
            regTop_ = savedTop;
        }
    }
    emitActiveAftersDownTo(0);
    emitScopeCleanupDownTo(0, span.line);
    for (uint32_t a = 0; a < arenaDepth_; ++a) emit(encodeABC(OpCode::ArenaExit, 0), span.line);
    emit(encodeABC(OpCode::Ret, retBase, retSlots), span.line);
}

void Compiler::compileLoopControlStmt(const frontend::LoopControlStmt& stmt, core::Span span) {
    if (loops_.empty()) return;

    size_t targetIdx = loops_.size() - 1;
    if (stmt.loopIndex) {
        uint32_t idx = 0;
        const std::string_view sv = *stmt.loopIndex;
        std::from_chars(sv.data(), sv.data() + sv.size(), idx);
        if (idx < loops_.size()) targetIdx = idx;
    }

    LoopContext& target = loops_[targetIdx];
    emitActiveAftersDownTo(target.afterDepth);
    emitScopeCleanupDownTo(target.scopeDepth, span.line);
    for (uint32_t a = arenaDepth_; a > target.arenaDepth; --a) emit(encodeABC(OpCode::ArenaExit, 0), span.line);

    const size_t jmpPos = emitJump(OpCode::Jmp, 0, span.line);
    if (stmt.kind == frontend::TokenKind::KwBreak) {
        target.breakPatches.push_back(jmpPos);
    } else {
        target.continuePatches.push_back(jmpPos);
    }
}

void Compiler::compileArenaStmt(const frontend::ArenaStmt& stmt) {
    const uint8_t savedTop = regTop_;
    uint8_t szReg = 0;
    if (const auto constSz = tryEvalConstInt(*stmt.sizeExpr)) {
        const int64_t staticNeed = static_cast<int64_t>(estimateStaticArenaBytes(*stmt.body));
        const int64_t finalSz = std::max(*constSz, staticNeed);
        szReg = allocRegs(1);
        emitIntConst(szReg, finalSz, stmt.sizeExpr->span.line);
    } else {
        szReg = compileExpr(*stmt.sizeExpr, std::nullopt, sema::kIntType);
    }
    emit(encodeABC(OpCode::ArenaEnter, szReg), stmt.sizeExpr->span.line);
    regTop_ = savedTop;

    ++arenaDepth_;
    compileStmt(*stmt.body);
    --arenaDepth_;

    emit(encodeABC(OpCode::ArenaExit, 0), stmt.body->span.line);
}

void Compiler::compileProvideStmt(const frontend::ProvideStmt& stmt) {
    compileStmt(*stmt.body);
}

const Compiler::ClassLayout* Compiler::findBoxedClassLayout(sema::TypeID srcType) const noexcept {
    sema::TypeID s = sema_->types.unwrapExact(srcType);
    if (s == sema::kUntypedIntType) s = sema::kIntType;
    if (s == sema::kUntypedFloatType) s = sema::kDoubleType;
    std::string_view fqn;
    if (s == sema::kLongType || s == sema::kUlongType) fqn = "kinet.core.BoxedLong";
    else if (sema_->types.isInteger(s)) fqn = "kinet.core.BoxedInt";
    else if (s == sema::kFloatType) fqn = "kinet.core.BoxedFloat";
    else if (sema_->types.isFloat(s)) fqn = "kinet.core.BoxedDouble";
    else if (s == sema::kBoolType) fqn = "kinet.core.BoxedBool";
    else if (s == sema::kStringType) fqn = "kinet.core.BoxedString";
    if (fqn.empty()) return nullptr;
    if (auto tid = sema_->types.lookupByFqn(fqn)) {
        return findLayout(*tid);
    }
    return nullptr;
}

bool Compiler::needsPrimitiveBoxing(sema::TypeID targetType, sema::TypeID srcType) const noexcept {
    sema::TypeID t = sema_->types.unwrapExact(targetType);
    while (t != sema::kErrorType) {
        const auto k = sema_->types.get(t).kind;
        if (k == sema::TypeKind::Nullable || k == sema::TypeKind::NonNull || k == sema::TypeKind::Exact) {
            t = sema_->types.get(t).inner;
        } else {
            break;
        }
    }
    const auto tk = sema_->types.get(t).kind;
    if (tk != sema::TypeKind::Template && tk != sema::TypeKind::Intersection) return false;
    return findBoxedClassLayout(srcType) != nullptr;
}

void Compiler::emitBoxValueIfNeeded(uint8_t dst, sema::TypeID targetType, uint8_t srcReg, sema::TypeID srcType, uint32_t line) {
    if (needsPrimitiveBoxing(targetType, srcType)) {
        if (const ClassLayout* boxLay = findBoxedClassLayout(srcType)) {
            emit(encodeABx(OpCode::NewObjSafe, dst, boxLay->classIdx), line);
            if (sema_->types.unwrapExact(srcType) == sema::kStringType) {
                emit(encodeABC(OpCode::SetFieldStr, dst, srcReg, 0), line);
            } else {
                emit(encodeABC(OpCode::SetField, dst, srcReg, 0), line);
            }
            return;
        }
    }
    const auto& tInfo = sema_->types.get(targetType);
    const auto& sInfo = sema_->types.get(srcType);

    if (tInfo.kind == sema::TypeKind::Union && sInfo.kind != sema::TypeKind::Union) {
        sema::TypeID concrete = srcType;
        if (concrete == sema::kUntypedIntType) concrete = sema::kIntType;
        if (concrete == sema::kUntypedFloatType) concrete = sema::kDoubleType;
        while (concrete != sema::kErrorType) {
            const auto k = sema_->types.get(concrete).kind;
            if (k == sema::TypeKind::Nullable || k == sema::TypeKind::NonNull || k == sema::TypeKind::Exact) {
                concrete = sema_->types.get(concrete).inner;
            } else {
                break;
            }
        }
        emitIntConst(dst, static_cast<int64_t>(concrete), line);
        const uint8_t w = std::max<uint8_t>(1, slotWidth(concrete));
        if (concrete == sema::kStringType) {
            emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(dst + 1), srcReg), line);
        } else {
            emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(dst + 1), srcReg, w), line);
        }
        return;
    }

    if (tInfo.kind == sema::TypeKind::Exceptional && sInfo.kind != sema::TypeKind::Exceptional) {
        const uint8_t w = slotWidth(tInfo.inner);
        if (w > 0) {
            if (tInfo.inner == sema::kStringType) {
                emit(encodeABC(OpCode::StrClone, dst, srcReg), line);
            } else {
                emit(encodeABC(OpCode::MovN, dst, srcReg, w), line);
            }
        }
        emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(dst + w)), line);
        return;
    }

    if (tInfo.kind != sema::TypeKind::Exceptional && sInfo.kind == sema::TypeKind::Exceptional) {
        const uint8_t w = slotWidth(sInfo.inner);
        emit(encodeABC(OpCode::TrapExceptional, static_cast<uint8_t>(srcReg + w)), line);
        if (w > 0 && dst != srcReg) {
            if (sInfo.inner == sema::kStringType) {
                emit(encodeABC(OpCode::StrClone, dst, srcReg), line);
            } else {
                emit(encodeABC(OpCode::MovN, dst, srcReg, w), line);
            }
        }
        return;
    }

    if (dst != srcReg) {
        emit(encodeABC(OpCode::MovN, dst, srcReg, std::max<uint8_t>(1, slotWidth(targetType))), line);
    }
}

void Compiler::compileTryStmt(const frontend::TryStmt& stmt) {
    if (stmt.afterBranch) activeAfters_.push_back(stmt.afterBranch.get());

    uint8_t errReg = 0;
    const uint8_t savedForHidden = regTop_;
    bool hasHiddenErr = false;
    if (stmt.errorVar) {
        if (LocalVar* ev = findLocal(*stmt.errorVar)) {
            errReg = ev->reg;
        }
    } else {
        errReg = allocRegs(1);
        hasHiddenErr = true;
    }

    const uint32_t tryStart = static_cast<uint32_t>(chunk_->code.size());
    compileStmt(*stmt.body);
    const size_t skipCatch = emitJump(OpCode::Jmp, 0, stmt.body->span.line);
    const uint32_t tryEnd = static_cast<uint32_t>(chunk_->code.size());
    const uint32_t handlerIp = tryEnd;

    chunk_->exceptionHandlers.insert(chunk_->exceptionHandlers.begin(), ExceptionHandler{
        .tryStart = tryStart,
        .tryEnd = tryEnd,
        .handlerIp = handlerIp,
        .errReg = errReg,
        .isUnwind = false,
        .arenaDepth = static_cast<uint16_t>(arenaDepth_)
    });

    std::vector<size_t> endJumps;
    endJumps.push_back(skipCatch);

    for (const auto& c : stmt.catches) {
        const uint8_t savedTop = regTop_;
        const uint8_t condReg = compileExpr(*c.condition, std::nullopt, sema::kBoolType);
        const size_t skipBranch = emitJump(OpCode::JmpIfFalse, condReg, c.condition->span.line);
        regTop_ = savedTop;

        const auto* bindingCast = std::get_if<frontend::CastExpr>(&c.condition->node);
        if (bindingCast && bindingCast->binding) {
            pushScope();
            sema::TypeID targetType = sema::kErrorType;
            if (auto found = sema_->types.lookupByName(bindingCast->targetType.name)) targetType = *found;
            const LocalVar alias = declareLocal(*bindingCast->binding, targetType, false);
            emit(encodeABC(OpCode::Mov, alias.reg, errReg), c.condition->span.line);
            if (const auto* blk = std::get_if<frontend::BlockStmt>(&c.body->node)) {
                for (const auto& st : blk->statements) compileStmt(*st);
            } else {
                compileStmt(*c.body);
            }
            popScope(c.span.line);
        } else {
            compileStmt(*c.body);
        }

        endJumps.push_back(emitJump(OpCode::Jmp, 0, c.span.line));
        patchJump(skipBranch, chunk_->code.size());
    }

    if (stmt.elseBranch) {
        compileStmt(*stmt.elseBranch);
    } else if (!stmt.catches.empty()) {
        emit(encodeABC(OpCode::Throw, errReg), stmt.body->span.line);
    }

    const size_t afterPos = chunk_->code.size();
    for (const size_t j : endJumps) patchJump(j, afterPos);

    if (stmt.afterBranch) {
        activeAfters_.pop_back();
        compileStmt(*stmt.afterBranch);
    }
    if (hasHiddenErr) regTop_ = savedForHidden;
}

uint8_t Compiler::compileExceptionalWrap(const frontend::ExceptionalWrapExpr& expr,
                                         uint8_t dst,
                                         sema::TypeID  ,
                                         core::Span span) {
    const sema::TypeID innerT = exprType(*expr.inner);
    const uint8_t innerW = slotWidth(innerT);
    const uint8_t exSlot = static_cast<uint8_t>(dst + innerW);

    emit(encodeABC(OpCode::LoadNull, exSlot), span.line);
    const uint32_t tryStart = static_cast<uint32_t>(chunk_->code.size());
    const uint8_t r = compileExpr(*expr.inner, dst, innerT, false);
    if (innerW > 0 && r != dst) {
        if (innerT == sema::kStringType) emit(encodeABC(OpCode::StrClone, dst, r), span.line);
        else emit(encodeABC(OpCode::MovN, dst, r, innerW), span.line);
    }
    const size_t doneJmp = emitJump(OpCode::Jmp, 0, span.line);
    const uint32_t tryEnd = static_cast<uint32_t>(chunk_->code.size());
    chunk_->exceptionHandlers.insert(chunk_->exceptionHandlers.begin(), ExceptionHandler{
        .tryStart = tryStart,
        .tryEnd = tryEnd,
        .handlerIp = tryEnd,
        .errReg = exSlot,
        .isUnwind = false,
        .arenaDepth = static_cast<uint16_t>(arenaDepth_)
    });
    for (uint8_t i = 0; i < innerW; ++i) {
        emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(dst + i)), span.line);
    }
    patchJump(doneJmp, chunk_->code.size());
    return dst;
}

void Compiler::compileConstructStmt(const frontend::ConstructStmt& stmt, core::Span span) {
    if (!currentClass_ || !hasThisReg_) return;
    auto rit = sema_->resolvedConstructs.find(&stmt);
    if (rit == sema_->resolvedConstructs.end() || !rit->second) return;
    const sema::MethodSig* ctorSig = rit->second;

    const ClassLayout* curLay = findLayout(currentClass_->typeId);
    const sema::ClassSymbol* baseSym = nullptr;
    uint8_t baseOff = 0;
    if (curLay) {
        for (const auto& [bTid, off] : curLay->baseFieldOffsets) {
            const sema::ClassSymbol* bs = sema_->findClassByType(bTid);
            if (bs && bs->decl && bs->decl->name == stmt.baseName) {
                baseSym = bs;
                baseOff = off;
                break;
            }
        }
    }

    uint16_t ctorIdx = 0xFFFFu;
    if (baseOff == 0) {
        if (auto fit = sigToFuncIdx_.find(ctorSig); fit != sigToFuncIdx_.end()) ctorIdx = fit->second;
    } else if (baseSym) {
        const auto savedCls = currentClass_;
        const auto savedMethod = currentMethod_;
        const size_t savedChunkIdx = static_cast<size_t>(chunk_ - module_.functions.data());
        const auto savedHasThis = hasThisReg_;
        const auto savedOff = thisFieldOffset_;
        const auto savedRegTop = regTop_;
        const auto savedScopes = scopes_;
        const auto savedDefers = deferScopes_;
        const auto savedLoops = loops_;
        const auto savedAfters = activeAfters_;
        const auto savedArenaDepth = arenaDepth_;
        const auto savedDeferCounterReg = deferCounterReg_;
        const auto savedNextDeferOrder = nextDeferOrder_;
        const auto savedUnwindDefers = methodUnwindDefers_;
        const auto savedNarrowed = narrowedUnionRegs_;
        const auto savedWhenStack = whenStack_;

        ctorIdx = static_cast<uint16_t>(module_.functions.size());
        std::string specName = std::string(savedCls->decl->name) + "::construct$" + std::string(stmt.baseName) + "#" + std::to_string(ctorIdx);
        module_.funcIndex.emplace(specName, ctorIdx);
        FunctionChunk fn;
        fn.name = std::move(specName);
        fn.returnSlots = 0;
        module_.functions.push_back(std::move(fn));

        compileMethod(*baseSym, *ctorSig, ctorIdx, baseOff);

        currentClass_ = savedCls;
        currentMethod_ = savedMethod;
        chunk_ = &module_.functions[savedChunkIdx];
        hasThisReg_ = savedHasThis;
        thisFieldOffset_ = savedOff;
        regTop_ = savedRegTop;
        scopes_ = savedScopes;
        deferScopes_ = savedDefers;
        loops_ = savedLoops;
        activeAfters_ = savedAfters;
        arenaDepth_ = savedArenaDepth;
        deferCounterReg_ = savedDeferCounterReg;
        nextDeferOrder_ = savedNextDeferOrder;
        methodUnwindDefers_ = savedUnwindDefers;
        narrowedUnionRegs_ = savedNarrowed;
        whenStack_ = savedWhenStack;
    }

    if (ctorIdx == 0xFFFFu) return;

    const uint8_t savedTop = regTop_;
    uint8_t paramSlots = 1;
    for (const auto& p : ctorSig->params) paramSlots = static_cast<uint8_t>(paramSlots + slotWidth(p.type));

    const uint8_t callBase = allocRegs(paramSlots);
    emit(encodeABC(OpCode::Mov, callBase, 0), span.line);

    std::vector<const frontend::Expr*> ordered(ctorSig->params.size(), nullptr);
    for (size_t i = 0; i < stmt.args.size(); ++i) {
        size_t pIdx = i;
        if (stmt.args[i].name) {
            for (size_t p = 0; p < ctorSig->params.size(); ++p) {
                if (ctorSig->params[p].name == *stmt.args[i].name) { pIdx = p; break; }
            }
        }
        if (pIdx < ordered.size() && !isDefaultPlaceholder(*stmt.args[i].value)) {
            ordered[pIdx] = stmt.args[i].value.get();
        }
    }

    uint8_t cursor = static_cast<uint8_t>(callBase + 1);
    for (size_t p = 0; p < ctorSig->params.size(); ++p) {
        const frontend::Expr* argExpr = ordered[p]
            ? ordered[p]
            : (ctorSig->params[p].defaultValueExpr
                ? ctorSig->params[p].defaultValueExpr
                : (ctorSig->decl && p < ctorSig->decl->params.size() ? ctorSig->decl->params[p].defaultValue.get() : nullptr));
        const uint8_t w = slotWidth(ctorSig->params[p].type);
        if (argExpr) {
            const uint8_t r = compileExpr(*argExpr, cursor, ctorSig->params[p].type, false);
            if (r != cursor) {
                if (ctorSig->params[p].type == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
                }
            }
        }
        cursor = static_cast<uint8_t>(cursor + w);
    }

    emit(encodeABx(OpCode::Call, callBase, ctorIdx), span.line);
    regTop_ = savedTop;
}

void Compiler::compileTupleUnpackStmt(const frontend::TupleUnpackStmt& stmt, core::Span span) {
    auto it = sema_->tupleUnpackTypes.find(&stmt);
    if (it == sema_->tupleUnpackTypes.end()) return;
    const auto& targetTypes = it->second;

    const sema::TypeID rhsType = exprType(*stmt.initializer);
    const uint8_t totalSlots = std::max<uint8_t>(1, slotWidth(rhsType));

    const uint8_t baseReg = regTop_;
    for (size_t i = 0; i < stmt.targets.size(); ++i) {
        (void)declareLocal(stmt.targets[i].name, targetTypes[i], false);
    }

    const uint8_t savedTop = regTop_;
    const uint8_t srcReg = compileExpr(*stmt.initializer, baseReg, rhsType, false);
    if (srcReg != baseReg) {
        emit(encodeABC(OpCode::MovN, baseReg, srcReg, totalSlots), span.line);
    }
    regTop_ = savedTop;
}

void Compiler::compileFieldInits(sema::TypeID targetType,
                                 uint8_t objReg,
                                 const std::vector<frontend::CallArg>& inits,
                                 core::Span span) {
    if (inits.empty()) return;
    const sema::TypeID baseType = sema_->types.unwrapExact(targetType);
    for (const auto& a : inits) {
        if (!a.name || !a.value) continue;
        const FieldLayout* fl = findFieldLayout(baseType, *a.name);
        if (!fl) continue;
        const uint8_t savedTop = regTop_;
        const auto* fCls = sema_->findClassByType(fl->type);
        const bool fieldOwned =
            (fl->decl && (fl->decl->memoryColor == frontend::TokenKind::KwScoped ||
                          fl->decl->memoryColor == frontend::TokenKind::KwManual)) ||
            (fCls && (fCls->classMemoryColor == sema::MemoryColor::Scoped ||
                      fCls->classMemoryColor == sema::MemoryColor::Manual));
        const uint8_t valReg = compileExpr(*a.value, std::nullopt, fl->type, fieldOwned);
        if (fl->bitFieldIdx >= 0) {
            emit(encodeABC(OpCode::SetBits, objReg, valReg, static_cast<uint8_t>(fl->bitFieldIdx)), span.line);
        } else if (fl->type == sema::kStringType) {
            emit(encodeABC(OpCode::SetFieldStr, objReg, valReg, fl->slotOffset), span.line);
            if (valReg >= savedTop) emit(encodeABC(OpCode::StrFree, valReg), span.line);
        } else {
            emit(encodeABC(OpCode::SetField, objReg, valReg, fl->slotOffset), span.line);
        }
        regTop_ = savedTop;
    }
}

uint8_t Compiler::compileCopyExpr(const frontend::CopyExpr& expr, uint8_t dst, bool allocOwned, core::Span span) {
    const sema::TypeID t = exprType(*expr.operand);
    const uint8_t savedTop = regTop_;
    const uint8_t srcReg = compileExpr(*expr.operand);
    if (t == sema::kStringType) {
        emit(encodeABC(OpCode::StrClone, dst, srcReg), span.line);
    } else if (isHeapRefType(t)) {
        emit(encodeABC(OpCode::CloneObj, dst, srcReg, allocOwned ? 1u : 0u), span.line);
    } else if (srcReg != dst) {
        emit(encodeABC(OpCode::MovN, dst, srcReg, std::max<uint8_t>(1, slotWidth(t))), span.line);
    }
    if (!expr.fieldInits.empty()) {
        compileFieldInits(t, dst, expr.fieldInits, span);
    }
    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileLambdaExpr(const frontend::LambdaExpr& expr, uint8_t dst, bool allocOwned, core::Span span) {
    auto lit = sema_->lambdaTargets.find(&expr);
    if (lit == sema_->lambdaTargets.end()) {
        reportError("Lambda has no resolved target contract", span);
        return dst;
    }
    const sema::ClassSymbol* contractSym = sema_->findClassByType(lit->second);
    if (!contractSym) return dst;
    if (contractSym->fqn == "kinet.core.CodeBlock" ||
        contractSym->fqn == "kinet.core.CodePredicate" ||
        contractSym->fqn == "kinet.core.CodeExpr") {
        std::vector<std::string_view> lambdaParams;
        if (!expr.methods.empty()) lambdaParams = expr.methods[0].params;
        std::vector<LocalVar> capturedVars;
        std::unordered_set<std::string_view> seenCaps;
        bool captureOuterThis = false;

        std::function<void(const frontend::Stmt*)> collectStmtFn;
        auto collectIdentsExpr = [&](auto&& selfE, const frontend::Expr* ex) -> void {
            if (!ex) return;
            std::visit(Overloaded{
                [&](const frontend::IdentExpr& id) {
                    if (std::find(lambdaParams.begin(), lambdaParams.end(), id.name) != lambdaParams.end()) return;
                    if (id.name == "this") {
                        if (hasThisReg_ && (currentClass_ || outerThisCaptureSlot_)) captureOuterThis = true;
                        return;
                    }
                    if (seenCaps.contains(id.name)) return;
                    if (LocalVar* lv = findLocal(id.name); lv && lv->name != "this" && !lv->isGlobalStatic) {
                        seenCaps.insert(id.name);
                        capturedVars.push_back(*lv);
                    } else if (activeLambdaCaptures_.contains(id.name)) {
                        seenCaps.insert(id.name);
                        const auto& pc = activeLambdaCaptures_.at(id.name);
                        capturedVars.push_back(LocalVar{
                            .name = id.name,
                            .type = pc.type,
                            .reg = pc.slotOffset,
                            .slots = pc.slots,
                            .isOwnedHeap = false,
                            .isManualHeap = false,
                            .isOwnedConcurrency = false,
                            .isGlobalStatic = true
                        });
                    } else if (hasThisReg_ && (currentClass_ || outerThisCaptureClass_)) {
                        const sema::TypeID ownerTid = currentClass_ ? currentClass_->typeId : outerThisCaptureClass_->typeId;
                        if (findFieldLayout(ownerTid, id.name) || sema_->resolvedCalls.contains(ex)) {
                            captureOuterThis = true;
                        }
                    }
                },
                [&](const frontend::GroupingExpr& g) { selfE(selfE, g.inner.get()); },
                [&](const frontend::UnaryExpr& u) { selfE(selfE, u.operand.get()); },
                [&](const frontend::BinaryExpr& b) { selfE(selfE, b.left.get()); selfE(selfE, b.right.get()); },
                [&](const frontend::TernaryExpr& t) { selfE(selfE, t.condition.get()); selfE(selfE, t.thenExpr.get()); selfE(selfE, t.elseExpr.get()); },
                [&](const frontend::MemberExpr& m) { selfE(selfE, m.object.get()); },
                [&](const frontend::IndexExpr& ix) { selfE(selfE, ix.object.get()); selfE(selfE, ix.index.get()); },
                [&](const frontend::CallExpr& c) {
                    selfE(selfE, c.callee.get());
                    for (const auto& a : c.args) selfE(selfE, a.value.get());
                },
                [&](const frontend::CastExpr& c) { selfE(selfE, c.expr.get()); },
                [&](const frontend::ArrayLiteralExpr& a) { for (const auto& el : a.elements) selfE(selfE, el.get()); },
                [&](const frontend::TupleExpr& te)       { for (const auto& el : te.elements) selfE(selfE, el.get()); },
                [&](const frontend::CopyExpr& c) {
                    selfE(selfE, c.operand.get());
                    for (const auto& a : c.fieldInits) selfE(selfE, a.value.get());
                },
                [&](const frontend::NewExpr& n) {
                    selfE(selfE, n.arraySize.get());
                    for (const auto& a : n.fieldInits) selfE(selfE, a.value.get());
                },
                [&](const frontend::WaitExpr& w) { selfE(selfE, w.operand.get()); },
                [&](const frontend::FunExpr& f) { selfE(selfE, f.target.get()); },
                [&](const frontend::ExceptionalWrapExpr& ew) { selfE(selfE, ew.inner.get()); },
                [&](const frontend::CascadeExpr& cas) {
                    selfE(selfE, cas.target.get());
                    selfE(selfE, cas.assignRhs.get());
                    for (const auto& a : cas.args) selfE(selfE, a.value.get());
                },
                [&](const frontend::RangeExpr& r) { selfE(selfE, r.start.get()); selfE(selfE, r.end.get()); },
                [&](const frontend::WhenExpr& w) {
                    selfE(selfE, w.subject.get());
                    for (const auto& br : w.branches) {
                        selfE(selfE, br.guard.get());
                        selfE(selfE, br.exprBody.get());
                        if (collectStmtFn) collectStmtFn(br.body.get());
                    }
                },
                [&](const frontend::LambdaExpr& lam) {
                    const auto savedP = lambdaParams;
                    for (const auto& lm : lam.methods) {
                        lambdaParams.insert(lambdaParams.end(), lm.params.begin(), lm.params.end());
                        selfE(selfE, lm.exprBody.get());
                        if (collectStmtFn) collectStmtFn(lm.body.get());
                        lambdaParams = savedP;
                    }
                },
                [&](const auto&) {}
            }, ex->node);
        };
        auto collectIdentsStmt = [&](auto&& selfS, const frontend::Stmt* st) -> void {
            if (!st) return;
            std::visit(Overloaded{
                [&](const frontend::BlockStmt& b) { for (const auto& s : b.statements) selfS(selfS, s.get()); },
                [&](const frontend::VarDeclStmt& v) { if (v.initializer) collectIdentsExpr(collectIdentsExpr, v.initializer.get()); },
                [&](const frontend::ExprStmt& e) { collectIdentsExpr(collectIdentsExpr, e.expr.get()); },
                [&](const frontend::IfStmt& i) {
                    for (const auto& br : i.branches) {
                        collectIdentsExpr(collectIdentsExpr, br.condition.get());
                        selfS(selfS, br.body.get());
                    }
                    selfS(selfS, i.elseBranch.get());
                    selfS(selfS, i.afterBranch.get());
                },
                [&](const frontend::WhileStmt& w) { collectIdentsExpr(collectIdentsExpr, w.condition.get()); selfS(selfS, w.body.get()); },
                [&](const frontend::DoWhileStmt& w) { selfS(selfS, w.body.get()); collectIdentsExpr(collectIdentsExpr, w.condition.get()); },
                [&](const frontend::ForCStmt& fc) {
                    selfS(selfS, fc.init.get());
                    collectIdentsExpr(collectIdentsExpr, fc.condition.get());
                    collectIdentsExpr(collectIdentsExpr, fc.step.get());
                    selfS(selfS, fc.body.get());
                },
                [&](const frontend::ForInStmt& fi) {
                    collectIdentsExpr(collectIdentsExpr, fi.startOrIterable.get());
                    collectIdentsExpr(collectIdentsExpr, fi.rangeEnd.get());
                    collectIdentsExpr(collectIdentsExpr, fi.step.get());
                    selfS(selfS, fi.body.get());
                },
                [&](const frontend::TryStmt& tr) {
                    selfS(selfS, tr.body.get());
                    for (const auto& cb : tr.catches) {
                        collectIdentsExpr(collectIdentsExpr, cb.condition.get());
                        selfS(selfS, cb.body.get());
                    }
                    selfS(selfS, tr.elseBranch.get());
                    selfS(selfS, tr.afterBranch.get());
                },
                [&](const frontend::ArenaStmt& ar) { collectIdentsExpr(collectIdentsExpr, ar.sizeExpr.get()); selfS(selfS, ar.body.get()); },
                [&](const frontend::DeleteStmt& dl) { collectIdentsExpr(collectIdentsExpr, dl.target.get()); },
                [&](const frontend::WhenStmt& ws) {
                    collectIdentsExpr(collectIdentsExpr, ws.subject.get());
                    for (const auto& br : ws.branches) {
                        collectIdentsExpr(collectIdentsExpr, br.guard.get());
                        collectIdentsExpr(collectIdentsExpr, br.exprBody.get());
                        selfS(selfS, br.body.get());
                    }
                },
                [&](const frontend::TupleUnpackStmt& tu) { collectIdentsExpr(collectIdentsExpr, tu.initializer.get()); },
                [&](const frontend::ReturnStmt& r) { for (const auto& v : r.values) collectIdentsExpr(collectIdentsExpr, v.get()); },
                [&](const frontend::DeferStmt& d) { selfS(selfS, d.body.get()); },
                [&](const frontend::EnsureStmt& e) { collectIdentsExpr(collectIdentsExpr, e.condition.get()); },
                [&](const auto&) {}
            }, st->node);
        };
        collectStmtFn = [&](const frontend::Stmt* st) { collectIdentsStmt(collectIdentsStmt, st); };
        if (!expr.methods.empty()) {
            collectIdentsExpr(collectIdentsExpr, expr.methods[0].exprBody.get());
            collectIdentsStmt(collectIdentsStmt, expr.methods[0].body.get());
        }
        (void)captureOuterThis;

        const int64_t tid = static_cast<int64_t>(module_.codeTemplates.size());
        CodeTemplateDesc desc;
        desc.lambda = &expr;
        for (const auto& cv : capturedVars) {
            const auto& cInfo = sema_->types.get(cv.type);
            desc.captures.push_back(CodeTemplateCapture{
                .name = std::string(cv.name),
                .typeId = cv.type,
                .isString = (cv.type == sema::kStringType),
                .isFloat = sema_->types.isFloat(cv.type),
                .isHandle = isHandleClass(cInfo.name)
            });
        }
        module_.codeTemplates.push_back(std::move(desc));

        if (capturedVars.empty()) {
            emitIntConst(dst, tid, span.line);
            return dst;
        }

        const uint8_t savedTop = regTop_;
        uint8_t totalSlots = 1;
        for (const auto& cv : capturedVars) totalSlots = static_cast<uint8_t>(totalSlots + std::max<uint8_t>(1, cv.slots));
        const uint8_t callBase = allocRegs(totalSlots);
        emitIntConst(callBase, tid, span.line);
        uint8_t cursor = static_cast<uint8_t>(callBase + 1);
        std::vector<uint8_t> strTemps;
        for (const auto& cv : capturedVars) {
            const uint8_t w = std::max<uint8_t>(1, cv.slots);
            if (cv.type == sema::kStringType) {
                emit(encodeABC(OpCode::StrClone, cursor, cv.reg), span.line);
                strTemps.push_back(cursor);
            } else {
                emit(encodeABC(OpCode::MovN, cursor, cv.reg, w), span.line);
            }
            cursor = static_cast<uint8_t>(cursor + w);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::CreateCodeTemplate)), span.line);
        for (const uint8_t sr : strTemps) {
            emit(encodeABC(OpCode::StrFree, sr), span.line);
        }
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }

    std::vector<const sema::MethodSig*> requiredMethods;
    auto collectEmbody = [&](auto&& self, const sema::ClassSymbol* cs) -> void {
        if (!cs) return;
        for (const sema::TypeID b : cs->bases) self(self, sema_->findClassByType(b));
        for (const auto& m : cs->methods) {
            if (m.isEmbody) requiredMethods.push_back(&m);
        }
    };
    collectEmbody(collectEmbody, contractSym);

    const uint32_t lamId = nextLambdaId_++;
    const auto clsIdx = static_cast<uint16_t>(module_.classes.size());
    ClassMetadata meta{
        .name = "$Lambda#" + std::to_string(lamId),
        .typeId = 0,
        .totalSlots = 0,
        .stringFieldOffsets = {},
        .refFieldOffsets = {},
        .baseClassIndices = {},
        .vtable = {}
    };
    if (const ClassLayout* cLay = findLayout(contractSym->typeId)) {
        meta.baseClassIndices.push_back(cLay->classIdx);
    }

    struct CapturedFieldInfo {
        std::string_view name{};
        sema::TypeID type = sema::kErrorType;
        uint8_t slotOffset = 0;
        uint8_t slots = 1;
        uint8_t srcReg = 0;
        bool fromParentCapture = false;
        bool cloneOnCapture = false;
        bool isBoxedCell = false;
        uint16_t cellClassIdx = 0;
    };
    std::vector<CapturedFieldInfo> lambdaCaps;
    std::unordered_set<std::string_view> seenRegCaps;
    bool captureOuterThis = false;
    std::vector<std::string_view> curLamParams;
    std::function<void(const frontend::Stmt*)> walkStmtCap;
    auto walkExprCap = [&](auto&& selfE, const frontend::Expr* ex) -> void {
        if (!ex) return;
        std::visit(Overloaded{
            [&](const frontend::IdentExpr& id) {
                if (std::find(curLamParams.begin(), curLamParams.end(), id.name) != curLamParams.end()) return;
                if (id.name == "this") {
                    if (hasThisReg_ && (currentClass_ || outerThisCaptureSlot_)) captureOuterThis = true;
                    return;
                }
                if (seenRegCaps.contains(id.name)) return;
                if (LocalVar* lv = findLocal(id.name); lv && lv->name != "this" && !lv->isGlobalStatic) {
                    seenRegCaps.insert(id.name);
                    if (lv->isBoxedCell) {
                        lambdaCaps.push_back(CapturedFieldInfo{
                            .name = id.name,
                            .type = lv->type,
                            .slotOffset = 0,
                            .slots = 1,
                            .srcReg = lv->reg,
                            .fromParentCapture = false,
                            .cloneOnCapture = false,
                            .isBoxedCell = true,
                            .cellClassIdx = lv->cellClassIdx
                        });
                    } else {
                        const bool shouldClone = !allocOwned && isHeapRefType(lv->type) && (lv->isOwnedHeap || lv->isManualHeap);
                        lambdaCaps.push_back(CapturedFieldInfo{
                            .name = id.name,
                            .type = lv->type,
                            .slotOffset = 0,
                            .slots = std::max<uint8_t>(1, lv->slots),
                            .srcReg = lv->reg,
                            .fromParentCapture = false,
                            .cloneOnCapture = shouldClone
                        });
                    }
                } else if (auto acit = activeLambdaCaptures_.find(id.name); acit != activeLambdaCaptures_.end()) {
                    seenRegCaps.insert(id.name);
                    lambdaCaps.push_back(CapturedFieldInfo{
                        .name = id.name,
                        .type = acit->second.type,
                        .slotOffset = 0,
                        .slots = acit->second.isBoxedCell ? uint8_t{1} : acit->second.slots,
                        .srcReg = acit->second.slotOffset,
                        .fromParentCapture = true,
                        .cloneOnCapture = false,
                        .isBoxedCell = acit->second.isBoxedCell,
                        .cellClassIdx = acit->second.cellClassIdx
                    });
                } else if (hasThisReg_ && (currentClass_ || outerThisCaptureClass_)) {
                    const sema::TypeID ownerTid = currentClass_ ? currentClass_->typeId : outerThisCaptureClass_->typeId;
                    if (findFieldLayout(ownerTid, id.name) || sema_->resolvedCalls.contains(ex)) {
                        captureOuterThis = true;
                    }
                }
            },
            [&](const frontend::GroupingExpr& g) { selfE(selfE, g.inner.get()); },
            [&](const frontend::UnaryExpr& u) { selfE(selfE, u.operand.get()); },
            [&](const frontend::BinaryExpr& b) { selfE(selfE, b.left.get()); selfE(selfE, b.right.get()); },
            [&](const frontend::TernaryExpr& t) { selfE(selfE, t.condition.get()); selfE(selfE, t.thenExpr.get()); selfE(selfE, t.elseExpr.get()); },
            [&](const frontend::MemberExpr& m) { selfE(selfE, m.object.get()); },
            [&](const frontend::IndexExpr& ix) { selfE(selfE, ix.object.get()); selfE(selfE, ix.index.get()); },
            [&](const frontend::CallExpr& c) {
                selfE(selfE, c.callee.get());
                for (const auto& a : c.args) selfE(selfE, a.value.get());
            },
            [&](const frontend::CastExpr& c) { selfE(selfE, c.expr.get()); },
            [&](const frontend::ArrayLiteralExpr& a) { for (const auto& el : a.elements) selfE(selfE, el.get()); },
            [&](const frontend::TupleExpr& te)       { for (const auto& el : te.elements) selfE(selfE, el.get()); },
            [&](const frontend::CopyExpr& c) { selfE(selfE, c.operand.get()); },
            [&](const frontend::WaitExpr& w) { selfE(selfE, w.operand.get()); },
            [&](const frontend::FunExpr& f) { selfE(selfE, f.target.get()); },
            [&](const frontend::ExceptionalWrapExpr& ew) { selfE(selfE, ew.inner.get()); },
            [&](const frontend::CascadeExpr& cas) {
                selfE(selfE, cas.target.get());
                selfE(selfE, cas.assignRhs.get());
                for (const auto& a : cas.args) selfE(selfE, a.value.get());
            },
            [&](const frontend::RangeExpr& r) { selfE(selfE, r.start.get()); selfE(selfE, r.end.get()); },
            [&](const frontend::WhenExpr& w) {
                selfE(selfE, w.subject.get());
                for (const auto& br : w.branches) {
                    selfE(selfE, br.guard.get());
                    selfE(selfE, br.exprBody.get());
                    if (walkStmtCap) walkStmtCap(br.body.get());
                }
            },
            [&](const frontend::LambdaExpr& lam) {
                const auto savedP = curLamParams;
                for (const auto& lm : lam.methods) {
                    curLamParams.insert(curLamParams.end(), lm.params.begin(), lm.params.end());
                    selfE(selfE, lm.exprBody.get());
                    if (walkStmtCap) walkStmtCap(lm.body.get());
                    curLamParams = savedP;
                }
            },
            [&](const auto&) {}
        }, ex->node);
    };
    walkStmtCap = [&](const frontend::Stmt* st) -> void {
        if (!st) return;
        std::visit(Overloaded{
            [&](const frontend::BlockStmt& b) { for (const auto& s : b.statements) walkStmtCap(s.get()); },
            [&](const frontend::VarDeclStmt& v) { if (v.initializer) walkExprCap(walkExprCap, v.initializer.get()); },
            [&](const frontend::ExprStmt& e) { walkExprCap(walkExprCap, e.expr.get()); },
            [&](const frontend::IfStmt& i) {
                for (const auto& br : i.branches) {
                    walkExprCap(walkExprCap, br.condition.get());
                    walkStmtCap(br.body.get());
                }
                walkStmtCap(i.elseBranch.get());
                walkStmtCap(i.afterBranch.get());
            },
            [&](const frontend::WhileStmt& w) { walkExprCap(walkExprCap, w.condition.get()); walkStmtCap(w.body.get()); },
            [&](const frontend::DoWhileStmt& w) { walkStmtCap(w.body.get()); walkExprCap(walkExprCap, w.condition.get()); },
            [&](const frontend::ForCStmt& fc) {
                walkStmtCap(fc.init.get());
                walkExprCap(walkExprCap, fc.condition.get());
                walkExprCap(walkExprCap, fc.step.get());
                walkStmtCap(fc.body.get());
            },
            [&](const frontend::ForInStmt& fi) {
                walkExprCap(walkExprCap, fi.startOrIterable.get());
                walkExprCap(walkExprCap, fi.rangeEnd.get());
                walkExprCap(walkExprCap, fi.step.get());
                walkStmtCap(fi.body.get());
            },
            [&](const frontend::TryStmt& tr) {
                walkStmtCap(tr.body.get());
                for (const auto& cb : tr.catches) {
                    walkExprCap(walkExprCap, cb.condition.get());
                    walkStmtCap(cb.body.get());
                }
                walkStmtCap(tr.elseBranch.get());
                walkStmtCap(tr.afterBranch.get());
            },
            [&](const frontend::ArenaStmt& ar) { walkExprCap(walkExprCap, ar.sizeExpr.get()); walkStmtCap(ar.body.get()); },
            [&](const frontend::DeleteStmt& dl) { walkExprCap(walkExprCap, dl.target.get()); },
            [&](const frontend::WhenStmt& ws) {
                walkExprCap(walkExprCap, ws.subject.get());
                for (const auto& br : ws.branches) {
                    walkExprCap(walkExprCap, br.guard.get());
                    walkExprCap(walkExprCap, br.exprBody.get());
                    walkStmtCap(br.body.get());
                }
            },
            [&](const frontend::TupleUnpackStmt& tu) { walkExprCap(walkExprCap, tu.initializer.get()); },
            [&](const frontend::ReturnStmt& r) { for (const auto& v : r.values) walkExprCap(walkExprCap, v.get()); },
            [&](const frontend::DeferStmt& d) { walkStmtCap(d.body.get()); },
            [&](const frontend::EnsureStmt& e) { walkExprCap(walkExprCap, e.condition.get()); },
            [&](const auto&) {}
        }, st->node);
    };
    for (const auto& lm : expr.methods) {
        curLamParams = lm.params;
        walkExprCap(walkExprCap, lm.exprBody.get());
        walkStmtCap(lm.body.get());
    }

    std::optional<uint8_t> newOuterThisSlot;
    std::unordered_map<std::string_view, LambdaCaptureSlot> newCapMap;
    if (captureOuterThis) {
        newOuterThisSlot = static_cast<uint8_t>(meta.totalSlots);
        meta.refFieldOffsets.push_back(*newOuterThisSlot);
        meta.totalSlots += 1;
    }
    for (auto& cap : lambdaCaps) {
        cap.slotOffset = static_cast<uint8_t>(meta.totalSlots);
        meta.totalSlots = static_cast<uint16_t>(meta.totalSlots + cap.slots);
        if (cap.isBoxedCell) {
            meta.refFieldOffsets.push_back(cap.slotOffset);
        } else if (cap.type == sema::kStringType) {
            meta.stringFieldOffsets.push_back(cap.slotOffset);
        } else if (isHeapRefType(cap.type)) {
            meta.refFieldOffsets.push_back(cap.slotOffset);
        }
        newCapMap.emplace(cap.name, LambdaCaptureSlot{
            .slotOffset = cap.slotOffset,
            .slots = cap.slots,
            .type = cap.type,
            .isBoxedCell = cap.isBoxedCell,
            .cellClassIdx = cap.cellClassIdx
        });
    }
    module_.classes.push_back(std::move(meta));

    const auto savedCls = currentClass_;
    const auto savedMethod = currentMethod_;
    const size_t savedChunkIdx = static_cast<size_t>(chunk_ - module_.functions.data());
    const auto savedHasThis = hasThisReg_;
    const auto savedOff = thisFieldOffset_;
    const auto savedRegTop = regTop_;
    const auto savedScopes = scopes_;
    const auto savedDefers = deferScopes_;
    const auto savedLoops = loops_;
    const auto savedAfters = activeAfters_;
    const auto savedArenaDepth = arenaDepth_;
    const auto savedDeferCounterReg = deferCounterReg_;
    const auto savedNextDeferOrder = nextDeferOrder_;
    const auto savedUnwindDefers = methodUnwindDefers_;
    const auto savedNarrowed = narrowedUnionRegs_;
    const auto savedWhenStack = whenStack_;
    const auto savedActiveCaps = std::move(activeLambdaCaptures_);
    const auto savedOuterThisSlot = outerThisCaptureSlot_;
    const auto savedOuterThisClass = outerThisCaptureClass_;

    activeLambdaCaptures_ = std::move(newCapMap);
    outerThisCaptureSlot_ = newOuterThisSlot;
    outerThisCaptureClass_ = savedCls ? savedCls : savedOuterThisClass;

    for (const auto& lm : expr.methods) {
        const sema::MethodSig* targetSig = nullptr;
        if (!lm.name && requiredMethods.size() == 1) {
            targetSig = requiredMethods[0];
        } else if (lm.name) {
            for (const sema::MethodSig* rm : requiredMethods) {
                if (rm->name == *lm.name) { targetSig = rm; break; }
            }
        }
        if (!targetSig) continue;

        const auto fnIdx = static_cast<uint16_t>(module_.functions.size());
        std::string fnName = "$Lambda#" + std::to_string(lamId) + "::" + std::string(targetSig->name);
        module_.funcIndex.emplace(fnName, fnIdx);
        FunctionChunk fn;
        fn.name = std::move(fnName);
        fn.returnSlots = slotWidth(targetSig->returnType);
        module_.functions.push_back(std::move(fn));

        const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(*targetSig));
        auto& vt = module_.classes[clsIdx].vtable;
        if (vslot >= vt.size()) vt.resize(vslot + 1, 0xFFFFu);
        vt[vslot] = fnIdx;

        currentClass_ = nullptr;
        currentMethod_ = targetSig;
        chunk_ = &module_.functions[fnIdx];
        hasThisReg_ = true;
        thisFieldOffset_ = 0;
        regTop_ = 0;
        arenaDepth_ = 0;
        deferCounterReg_.reset();
        nextDeferOrder_ = 0;
        methodUnwindDefers_.clear();
        narrowedUnionRegs_.clear();
        whenStack_.clear();
        scopes_.clear();
        deferScopes_.clear();
        loops_.clear();
        activeAfters_.clear();
        pushScope();

        (void)declareLocal("this", contractSym->typeId, false);
        for (size_t i = 0; i < lm.params.size() && i < targetSig->params.size(); ++i) {
            (void)declareLocal(lm.params[i], targetSig->params[i].type, false);
        }
        chunk_->paramSlots = regTop_;

        if (lm.exprBody) {
            if (chunk_->returnSlots > 0) {
                const uint8_t retBase = allocRegs(chunk_->returnSlots);
                const uint8_t r = compileExpr(*lm.exprBody, retBase, targetSig->returnType, false);
                if (r != retBase) {
                    if (targetSig->returnType == sema::kStringType) {
                        emit(encodeABC(OpCode::StrClone, retBase, r), lm.span.line);
                    } else {
                        emit(encodeABC(OpCode::MovN, retBase, r, chunk_->returnSlots), lm.span.line);
                    }
                }
                popScope(lm.span.line);
                emit(encodeABC(OpCode::Ret, retBase, chunk_->returnSlots), lm.span.line);
            } else {
                const uint8_t st = regTop_;
                (void)compileExpr(*lm.exprBody);
                regTop_ = st;
                popScope(lm.span.line);
                emit(encodeABC(OpCode::Ret, 0, 0), lm.span.line);
            }
        } else if (lm.body) {
            if (const auto* blk = std::get_if<frontend::BlockStmt>(&lm.body->node)) {
                for (const auto& s : blk->statements) compileStmt(*s);
            } else {
                compileStmt(*lm.body);
            }
            popScope(lm.span.line);
            if (chunk_->code.empty() || decodeOp(chunk_->code.back()) != OpCode::Ret) {
                emit(encodeABC(OpCode::Ret, 0, 0), lm.span.line);
            }
        }
    }

    currentClass_ = savedCls;
    currentMethod_ = savedMethod;
    chunk_ = &module_.functions[savedChunkIdx];
    hasThisReg_ = savedHasThis;
    thisFieldOffset_ = savedOff;
    regTop_ = savedRegTop;
    scopes_ = savedScopes;
    deferScopes_ = savedDefers;
    loops_ = savedLoops;
    activeAfters_ = savedAfters;
    arenaDepth_ = savedArenaDepth;
    deferCounterReg_ = savedDeferCounterReg;
    nextDeferOrder_ = savedNextDeferOrder;
    methodUnwindDefers_ = savedUnwindDefers;
    narrowedUnionRegs_ = savedNarrowed;
    whenStack_ = savedWhenStack;
    activeLambdaCaptures_ = std::move(savedActiveCaps);
    outerThisCaptureSlot_ = savedOuterThisSlot;
    outerThisCaptureClass_ = savedOuterThisClass;

    emit(encodeABx(allocOwned ? OpCode::NewObjOwned : OpCode::NewObjSafe, dst, clsIdx), span.line);
    if (newOuterThisSlot) {
        const uint8_t saved = regTop_;
        uint8_t srcThis = 0;
        if (outerThisCaptureSlot_) {
            srcThis = allocRegs(1);
            emit(encodeABC(OpCode::GetField, srcThis, 0, *outerThisCaptureSlot_), span.line);
        }
        emit(encodeABC(OpCode::SetField, dst, srcThis, *newOuterThisSlot), span.line);
        regTop_ = saved;
    }
    for (const auto& cap : lambdaCaps) {
        const uint8_t saved = regTop_;
        uint8_t srcReg = cap.srcReg;
        if (cap.isBoxedCell) {
            if (cap.fromParentCapture) {
                srcReg = allocRegs(1);
                emit(encodeABC(OpCode::GetField, srcReg, 0, cap.srcReg), span.line);
            }
            emit(encodeABC(OpCode::SetField, dst, srcReg, cap.slotOffset), span.line);
            regTop_ = saved;
            continue;
        }
        if (cap.fromParentCapture) {
            srcReg = allocRegs(cap.slots);
            if (cap.type == sema::kStringType) {
                emit(encodeABC(OpCode::GetFieldStr, srcReg, 0, cap.srcReg), span.line);
            } else {
                for (uint8_t s = 0; s < cap.slots; ++s) {
                    emit(encodeABC(OpCode::GetField, static_cast<uint8_t>(srcReg + s), 0,
                                   static_cast<uint8_t>(cap.srcReg + s)), span.line);
                }
            }
        }
        if (cap.type == sema::kStringType) {
            emit(encodeABC(OpCode::SetFieldStr, dst, srcReg, cap.slotOffset), span.line);
            if (cap.fromParentCapture) emit(encodeABC(OpCode::StrFree, srcReg), span.line);
        } else if (cap.cloneOnCapture) {
            const uint8_t cloneReg = allocRegs(1);
            emit(encodeABC(OpCode::CloneObj, cloneReg, srcReg, 0u), span.line);
            emit(encodeABC(OpCode::SetField, dst, cloneReg, cap.slotOffset), span.line);
        } else {
            for (uint8_t s = 0; s < cap.slots; ++s) {
                emit(encodeABC(OpCode::SetField, dst, static_cast<uint8_t>(srcReg + s),
                               static_cast<uint8_t>(cap.slotOffset + s)), span.line);
            }
        }
        regTop_ = saved;
    }
    return dst;
}

uint8_t Compiler::compileMethodRef(const frontend::Expr& expr,
                                   const sema::SemaContext::MethodRefTarget& mr,
                                   uint8_t dst,
                                   bool allocOwned) {
    const uint32_t mrId = nextLambdaId_++;
    const uint16_t clsIdx = static_cast<uint16_t>(module_.classes.size());
    ClassMetadata meta;
    meta.name = "$MethodRef#" + std::to_string(mrId);
    meta.typeId = static_cast<uint32_t>(0x61000000u + mrId);
    meta.totalSlots = mr.isStatic ? 0 : 1;
    if (!mr.isStatic) {
        meta.refFieldOffsets.push_back(0);
    }
    if (const ClassLayout* cLay = findLayout(mr.targetContractType)) {
        meta.baseClassIndices.push_back(cLay->classIdx);
    }
    module_.classes.push_back(std::move(meta));

    const auto fnIdx = static_cast<uint16_t>(module_.functions.size());
    std::string fnName = "$MethodRef#" + std::to_string(mrId) + "::" + std::string(mr.contractMethod->name);
    module_.funcIndex.emplace(fnName, fnIdx);
    FunctionChunk fn;
    fn.name = std::move(fnName);
    fn.returnSlots = slotWidth(mr.contractMethod->returnType);
    module_.functions.push_back(std::move(fn));

    const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(*mr.contractMethod));
    auto& vt = module_.classes[clsIdx].vtable;
    if (vslot >= vt.size()) vt.resize(vslot + 1, 0xFFFFu);
    vt[vslot] = fnIdx;

    {
        const auto savedCls = currentClass_;
        const auto savedMethod = currentMethod_;
        const size_t savedChunkIdx = static_cast<size_t>(chunk_ - module_.functions.data());
        const auto savedHasThis = hasThisReg_;
        const auto savedRegTop = regTop_;
        const auto savedMaxTempReg = maxTempReg_;

        currentClass_ = nullptr;
        currentMethod_ = mr.contractMethod;
        chunk_ = &module_.functions[fnIdx];
        hasThisReg_ = true;
        regTop_ = 1;
        maxTempReg_ = 1;

        uint8_t paramSlots = 1;
        std::vector<std::pair<uint8_t, uint8_t>> paramRegWidths;
        for (const auto& p : mr.contractMethod->params) {
            const uint8_t pw = std::max<uint8_t>(1, slotWidth(p.type));
            const uint8_t pr = allocRegs(pw);
            paramRegWidths.push_back({pr, pw});
            paramSlots = static_cast<uint8_t>(paramSlots + pw);
        }
        chunk_->paramSlots = paramSlots;

        const uint8_t retW = slotWidth(mr.contractMethod->returnType);
        uint8_t argTotal = mr.isStatic ? 0 : 1;
        for (const auto& pw : paramRegWidths) argTotal = static_cast<uint8_t>(argTotal + pw.second);
        const uint8_t callBase = allocRegs(std::max<uint8_t>(std::max<uint8_t>(1, retW), argTotal));

        uint8_t cur = callBase;
        if (!mr.isStatic) {
            emit(encodeABC(OpCode::GetField, cur, 0, 0), expr.span.line);
            cur = static_cast<uint8_t>(cur + 1);
        }
        for (const auto& [pr, pw] : paramRegWidths) {
            emit(encodeABC(OpCode::MovN, cur, pr, pw), expr.span.line);
            cur = static_cast<uint8_t>(cur + pw);
        }

        const bool canVirtual = !mr.isStatic && !mr.targetMethod->isClassManage && !(mr.targetMethod->decl && mr.targetMethod->decl->isConstructor);
        if (canVirtual) {
            const uint16_t tSlot = module_.getOrCreateVtableSlot(vtableKey(*mr.targetMethod));
            emit(encodeABx(OpCode::CallVirtual, callBase, tSlot), expr.span.line);
        } else if (auto fit = sigToFuncIdx_.find(mr.targetMethod); fit != sigToFuncIdx_.end()) {
            emit(encodeABx(OpCode::Call, callBase, fit->second), expr.span.line);
        }

        if (retW == 0) {
            emit(encodeABC(OpCode::Ret, 0, 0), expr.span.line);
        } else {
            emit(encodeABC(OpCode::Ret, callBase, retW), expr.span.line);
        }
        chunk_->maxRegs = std::max<uint8_t>(maxTempReg_, regTop_);

        currentClass_ = savedCls;
        currentMethod_ = savedMethod;
        chunk_ = &module_.functions[savedChunkIdx];
        hasThisReg_ = savedHasThis;
        regTop_ = savedRegTop;
        maxTempReg_ = savedMaxTempReg;
    }

    emit(encodeABx(allocOwned ? OpCode::NewObjOwned : OpCode::NewObjSafe, dst, clsIdx), expr.span.line);
    if (!mr.isStatic) {
        const uint8_t savedTop = regTop_;
        uint8_t recvReg = 0;
        if (mr.isImplicitThis) {
            if (outerThisCaptureSlot_) {
                recvReg = allocRegs(1);
                emit(encodeABC(OpCode::GetField, recvReg, 0, *outerThisCaptureSlot_), expr.span.line);
            }
        } else if (const auto* me = std::get_if<frontend::MemberExpr>(&expr.node)) {
            recvReg = compileExpr(*me->object);
        }
        emit(encodeABC(OpCode::SetField, dst, recvReg, 0), expr.span.line);
        regTop_ = savedTop;
    }
    return dst;
}

uint8_t Compiler::compileWhen(const frontend::Expr& subject,
                              const std::vector<frontend::WhenBranch>& branches,
                              uint8_t dst,
                              sema::TypeID expectedType,
                              bool isExpr,
                              core::Span span) {
    const uint8_t savedTop = regTop_;
    const sema::TypeID subjType = exprType(subject);
    const uint8_t subjReg = compileExpr(subject);
    const bool subjIsFloat = sema_->types.isFloat(subjType);
    const bool subjIsStr = (subjType == sema::kStringType);

    std::vector<size_t> endJumps;
    if (isExpr) {
        whenStack_.push_back(WhenCompileCtx{
            .dstReg = dst,
            .resultType = expectedType,
            .endJumps = &endJumps
        });
    }

    for (const auto& br : branches) {
        std::vector<size_t> skipBranchJumps;

        struct TuplePatBind {
            std::string_view name;
            sema::TypeID type;
            uint8_t slotOffset;
        };
        std::vector<TuplePatBind> tupleBindings;

        if (!br.isOther) {
            if (br.phasePattern) {
                const uint8_t condSaved = regTop_;
                const uint8_t curPhReg = allocRegs(1);
                const uint8_t expPhReg = allocRegs(1);
                const uint8_t cmpReg = allocRegs(1);
                emit(encodeABC(OpCode::PhaseGet, curPhReg, subjReg), br.span.line);
                int pIdx = -1;
                if (const sema::ClassSymbol* subjCls = sema_->findClassByType(subjType)) {
                    pIdx = subjCls->findPhaseIndex(*br.phasePattern);
                }
                emitIntConst(expPhReg, static_cast<int64_t>(pIdx), br.span.line);
                emit(encodeABC(OpCode::CmpEqI64, cmpReg, curPhReg, expPhReg), br.span.line);
                skipBranchJumps.push_back(emitJump(OpCode::JmpIfFalse, cmpReg, br.span.line));
                regTop_ = condSaved;
            } else if (br.typePattern) {
                const uint8_t condSaved = regTop_;
                const uint8_t cmpReg = allocRegs(1);
                if (sema_->types.get(subjType).kind == sema::TypeKind::Union) {
                    if (auto found = sema_->types.lookupByName(br.typePattern->name)) {
                        emit(encodeABC(OpCode::LoadBool, cmpReg, 0), br.span.line);
                        for (const sema::TypeID elTid : sema_->types.get(subjType).elements) {
                            sema::TypeID baseEl = elTid;
                            while (baseEl != sema::kErrorType) {
                                const auto k = sema_->types.get(baseEl).kind;
                                if (k == sema::TypeKind::Nullable || k == sema::TypeKind::NonNull || k == sema::TypeKind::Exact) {
                                    baseEl = sema_->types.get(baseEl).inner;
                                } else {
                                    break;
                                }
                            }
                            if (elTid == *found || baseEl == *found) {
                                const uint8_t tagReg = allocRegs(1);
                                const uint8_t eqReg = allocRegs(1);
                                emitIntConst(tagReg, static_cast<int64_t>(elTid), br.span.line);
                                emit(encodeABC(OpCode::CmpEqI64, eqReg, subjReg, tagReg), br.span.line);
                                emit(encodeABC(OpCode::BorI64, cmpReg, cmpReg, eqReg), br.span.line);
                            }
                        }
                    } else {
                        emit(encodeABC(OpCode::LoadBool, cmpReg, 0), br.span.line);
                    }
                } else {
                    std::optional<sema::TypeID> found;
                    if (auto rit = sema_->resolvedTypePatterns.find(&*br.typePattern); rit != sema_->resolvedTypePatterns.end()) {
                        found = rit->second;
                    } else {
                        found = sema_->types.lookupByName(br.typePattern->name);
                    }
                    if (found) {
                        if (const ClassLayout* lay = findLayout(*found)) {
                            if (lay->classIdx <= 255) {
                                emit(encodeABC(OpCode::IsInstance, cmpReg, subjReg, static_cast<uint8_t>(lay->classIdx)), br.span.line);
                            } else {
                                emit(encodeABC(OpCode::Mov, cmpReg, subjReg), br.span.line);
                                emit(encodeABx(OpCode::IsInstanceWide, cmpReg, static_cast<uint16_t>(lay->classIdx)), br.span.line);
                            }
                        } else {
                            emit(encodeABC(OpCode::LoadBool, cmpReg, 0), br.span.line);
                        }
                    } else {
                        emit(encodeABC(OpCode::LoadBool, cmpReg, 0), br.span.line);
                    }
                }
                skipBranchJumps.push_back(emitJump(OpCode::JmpIfFalse, cmpReg, br.span.line));
                regTop_ = condSaved;
            } else {
                std::vector<size_t> matchJumps;
                for (const auto& pat : br.patterns) {
                    const uint8_t patSaved = regTop_;
                    const uint8_t cmpReg = allocRegs(1);
                    if (const auto* tupPat = std::get_if<frontend::TupleExpr>(&pat->node);
                        tupPat && sema_->types.get(subjType).kind == sema::TypeKind::Tuple) {
                        const auto& subjElems = sema_->types.get(subjType).elements;
                        std::vector<size_t> elFailJumps;
                        uint8_t elOff = 0;
                        for (size_t i = 0; i < tupPat->elements.size() && i < subjElems.size(); ++i) {
                            const auto& elPat = tupPat->elements[i];
                            const sema::TypeID elType = subjElems[i];
                            const uint8_t elReg = static_cast<uint8_t>(subjReg + elOff);
                            if (const auto* castPat = std::get_if<frontend::CastExpr>(&elPat->node)) {
                                const bool isLeadingAs = (castPat->expr == nullptr);
                                const frontend::IdentExpr* castId = castPat->expr
                                    ? std::get_if<frontend::IdentExpr>(&castPat->expr->node)
                                    : nullptr;
                                const bool isUnboundCastIdent = (castId && !findLocal(castId->name));
                                if (isLeadingAs || isUnboundCastIdent) {
                                    const sema::TypeID patType = exprType(*elPat);
                                    std::optional<std::string_view> bindName;
                                    if (isUnboundCastIdent) bindName = castId->name;
                                    else if (castPat->binding) bindName = *castPat->binding;
                                    if (sema_->types.get(elType).kind == sema::TypeKind::Union) {
                                        sema::TypeID baseP = patType;
                                        while (baseP != sema::kErrorType) {
                                            const auto k = sema_->types.get(baseP).kind;
                                            if (k == sema::TypeKind::Nullable || k == sema::TypeKind::NonNull || k == sema::TypeKind::Exact) {
                                                baseP = sema_->types.get(baseP).inner;
                                            } else {
                                                break;
                                            }
                                        }
                                        const uint8_t tagReg = allocRegs(1);
                                        const uint8_t tagOk = allocRegs(1);
                                        emitIntConst(tagReg, static_cast<int64_t>(baseP), elPat->span.line);
                                        emit(encodeABC(OpCode::CmpEqI64, tagOk, elReg, tagReg), elPat->span.line);
                                        elFailJumps.push_back(emitJump(OpCode::JmpIfFalse, tagOk, elPat->span.line));
                                        if (bindName && *bindName != "_") {
                                            tupleBindings.push_back(TuplePatBind{*bindName, patType, static_cast<uint8_t>(elOff + 1)});
                                        }
                                    } else {
                                        if (const ClassLayout* lay = findLayout(patType)) {
                                            const uint8_t isInstReg = allocRegs(1);
                                            if (lay->classIdx <= 255) {
                                                emit(encodeABC(OpCode::IsInstance, isInstReg, elReg, static_cast<uint8_t>(lay->classIdx)), elPat->span.line);
                                            } else {
                                                emit(encodeABC(OpCode::Mov, isInstReg, elReg), elPat->span.line);
                                                emit(encodeABx(OpCode::IsInstanceWide, isInstReg, static_cast<uint16_t>(lay->classIdx)), elPat->span.line);
                                            }
                                            elFailJumps.push_back(emitJump(OpCode::JmpIfFalse, isInstReg, elPat->span.line));
                                        }
                                        if (bindName && *bindName != "_") {
                                            tupleBindings.push_back(TuplePatBind{*bindName, patType, elOff});
                                        }
                                    }
                                    elOff = static_cast<uint8_t>(elOff + slotWidth(elType));
                                    continue;
                                }
                            }
                            if (const auto* id = std::get_if<frontend::IdentExpr>(&elPat->node)) {
                                if (id->name == "_" || !findLocal(id->name)) {
                                    if (id->name != "_") {
                                        tupleBindings.push_back(TuplePatBind{id->name, elType, elOff});
                                    }
                                    elOff = static_cast<uint8_t>(elOff + slotWidth(elType));
                                    continue;
                                }
                            }
                            if (const auto* range = std::get_if<frontend::RangeExpr>(&elPat->node)) {
                                const bool elF = sema_->types.isFloat(elType);
                                const uint8_t startReg = compileExpr(*range->start, std::nullopt, elType);
                                const uint8_t endReg = compileExpr(*range->end, std::nullopt, elType);
                                const uint8_t geReg = allocRegs(1);
                                const uint8_t leReg = allocRegs(1);
                                emit(encodeABC(elF ? OpCode::CmpGeF64 : OpCode::CmpGeI64, geReg, elReg, startReg), elPat->span.line);
                                elFailJumps.push_back(emitJump(OpCode::JmpIfFalse, geReg, elPat->span.line));
                                const OpCode upperOp = range->isExclusive
                                    ? (elF ? OpCode::CmpLtF64 : OpCode::CmpLtI64)
                                    : (elF ? OpCode::CmpLeF64 : OpCode::CmpLeI64);
                                emit(encodeABC(upperOp, leReg, elReg, endReg), elPat->span.line);
                                elFailJumps.push_back(emitJump(OpCode::JmpIfFalse, leReg, elPat->span.line));
                            } else if (sema_->types.get(elType).kind == sema::TypeKind::Union) {
                                sema::TypeID pType = exprType(*elPat);
                                if (pType == sema::kUntypedIntType) pType = sema::kIntType;
                                if (pType == sema::kUntypedFloatType) pType = sema::kDoubleType;
                                sema::TypeID baseP = pType;
                                while (baseP != sema::kErrorType) {
                                    const auto k = sema_->types.get(baseP).kind;
                                    if (k == sema::TypeKind::Nullable || k == sema::TypeKind::NonNull || k == sema::TypeKind::Exact) {
                                        baseP = sema_->types.get(baseP).inner;
                                    } else {
                                        break;
                                    }
                                }
                                const uint8_t tagReg = allocRegs(1);
                                const uint8_t tagOk = allocRegs(1);
                                emitIntConst(tagReg, static_cast<int64_t>(baseP), elPat->span.line);
                                emit(encodeABC(OpCode::CmpEqI64, tagOk, elReg, tagReg), elPat->span.line);
                                elFailJumps.push_back(emitJump(OpCode::JmpIfFalse, tagOk, elPat->span.line));
                                const uint8_t patReg = compileExpr(*elPat, std::nullopt, baseP);
                                const uint8_t payReg = static_cast<uint8_t>(elReg + 1);
                                const uint8_t payOk = allocRegs(1);
                                if (baseP == sema::kStringType) {
                                    emit(encodeABC(OpCode::StrEq, payOk, payReg, patReg), elPat->span.line);
                                    if (patReg >= patSaved + 1) emit(encodeABC(OpCode::StrFree, patReg), elPat->span.line);
                                } else {
                                    emit(encodeABC(sema_->types.isFloat(baseP) ? OpCode::CmpEqF64 : OpCode::CmpEqI64,
                                                   payOk, payReg, patReg), elPat->span.line);
                                }
                                elFailJumps.push_back(emitJump(OpCode::JmpIfFalse, payOk, elPat->span.line));
                            } else {
                                const uint8_t patReg = compileExpr(*elPat, std::nullopt, elType);
                                if (elType == sema::kStringType) {
                                    emit(encodeABC(OpCode::StrEq, cmpReg, elReg, patReg), elPat->span.line);
                                    if (patReg >= patSaved + 1) emit(encodeABC(OpCode::StrFree, patReg), elPat->span.line);
                                } else {
                                    emit(encodeABC(sema_->types.isFloat(elType) ? OpCode::CmpEqF64 : OpCode::CmpEqI64,
                                                   cmpReg, elReg, patReg), elPat->span.line);
                                }
                                elFailJumps.push_back(emitJump(OpCode::JmpIfFalse, cmpReg, elPat->span.line));
                            }
                            elOff = static_cast<uint8_t>(elOff + slotWidth(elType));
                        }
                        matchJumps.push_back(emitJump(OpCode::Jmp, 0, pat->span.line));
                        const size_t elFailPos = chunk_->code.size();
                        for (const size_t fj : elFailJumps) patchJump(fj, elFailPos);
                    } else if (const auto* range = std::get_if<frontend::RangeExpr>(&pat->node)) {
                        const uint8_t startReg = compileExpr(*range->start, std::nullopt, subjType);
                        const uint8_t endReg = compileExpr(*range->end, std::nullopt, subjType);
                        const uint8_t geReg = allocRegs(1);
                        const uint8_t leReg = allocRegs(1);
                        emit(encodeABC(subjIsFloat ? OpCode::CmpGeF64 : OpCode::CmpGeI64, geReg, subjReg, startReg), pat->span.line);
                        const size_t failRange = emitJump(OpCode::JmpIfFalse, geReg, pat->span.line);
                        const OpCode upperOp = range->isExclusive
                            ? (subjIsFloat ? OpCode::CmpLtF64 : OpCode::CmpLtI64)
                            : (subjIsFloat ? OpCode::CmpLeF64 : OpCode::CmpLeI64);
                        emit(encodeABC(upperOp, leReg, subjReg, endReg), pat->span.line);
                        matchJumps.push_back(emitJump(OpCode::JmpIfTrue, leReg, pat->span.line));
                        patchJump(failRange, chunk_->code.size());
                    } else {
                        const uint8_t patReg = compileExpr(*pat, std::nullopt, subjType);
                        if (subjIsStr) {
                            emit(encodeABC(OpCode::StrEq, cmpReg, subjReg, patReg), pat->span.line);
                            if (patReg >= patSaved + 1) emit(encodeABC(OpCode::StrFree, patReg), pat->span.line);
                        } else {
                            emit(encodeABC(subjIsFloat ? OpCode::CmpEqF64 : OpCode::CmpEqI64, cmpReg, subjReg, patReg), pat->span.line);
                        }
                        matchJumps.push_back(emitJump(OpCode::JmpIfTrue, cmpReg, pat->span.line));
                    }
                    regTop_ = patSaved;
                }
                skipBranchJumps.push_back(emitJump(OpCode::Jmp, 0, br.span.line));
                const size_t matchedPos = chunk_->code.size();
                for (const size_t mj : matchJumps) patchJump(mj, matchedPos);
            }
        }

        pushScope();
        if (br.typePattern) {
            sema::TypeID patType = sema::kErrorType;
            if (auto found = sema_->types.lookupByName(br.typePattern->name)) patType = *found;
            const bool fromUnion = (sema_->types.get(subjType).kind == sema::TypeKind::Union);
            const uint8_t payloadReg = fromUnion ? static_cast<uint8_t>(subjReg + 1) : subjReg;
            if (br.typeBinding) {
                const LocalVar alias = declareLocal(*br.typeBinding, patType, false);
                emit(encodeABC(OpCode::MovN, alias.reg, payloadReg, alias.slots), br.span.line);
            } else if (fromUnion) {
                if (const auto* subjId = std::get_if<frontend::IdentExpr>(&subject.node)) {
                    narrowedUnionRegs_.back()[subjId->name] = patType;
                }
            }
        } else if (!tupleBindings.empty()) {
            std::unordered_set<std::string_view> seenBind;
            for (const auto& tb : tupleBindings) {
                if (!seenBind.insert(tb.name).second) continue;
                const LocalVar alias = declareLocal(tb.name, tb.type, false);
                const uint8_t srcEl = static_cast<uint8_t>(subjReg + tb.slotOffset);
                if (tb.type == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, alias.reg, srcEl), br.span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, alias.reg, srcEl, alias.slots), br.span.line);
                }
            }
        }

        if (br.guard) {
            const uint8_t gSaved = regTop_;
            const uint8_t gReg = compileExpr(*br.guard, std::nullopt, sema::kBoolType);
            skipBranchJumps.push_back(emitJump(OpCode::JmpIfFalse, gReg, br.guard->span.line));
            regTop_ = gSaved;
        }

        if (br.exprBody) {
            const uint8_t r = compileExpr(*br.exprBody, isExpr ? std::optional<uint8_t>(dst) : std::nullopt, expectedType, false);
            if (isExpr && r != dst) {
                const uint8_t w = std::max<uint8_t>(1, slotWidth(expectedType));
                if (expectedType == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, dst, r), br.exprBody->span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, dst, r, w), br.exprBody->span.line);
                }
            }
        } else if (br.body) {
            if (const auto* block = std::get_if<frontend::BlockStmt>(&br.body->node)) {
                for (const auto& st : block->statements) compileStmt(*st);
            } else {
                compileStmt(*br.body);
            }
        }
        popScope(br.span.line);
        endJumps.push_back(emitJump(OpCode::Jmp, 0, br.span.line));

        const size_t nextBranchPos = chunk_->code.size();
        for (const size_t sj : skipBranchJumps) patchJump(sj, nextBranchPos);
    }

    const size_t afterWhen = chunk_->code.size();
    for (const size_t ej : endJumps) patchJump(ej, afterWhen);

    if (isExpr) whenStack_.pop_back();
    if (subjIsStr && subjReg >= savedTop) emit(encodeABC(OpCode::StrFree, subjReg), span.line);
    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileExpr(const frontend::Expr& expr,
                              std::optional<uint8_t> targetReg,
                              sema::TypeID expectedType,
                              bool allocOwned) {
    sema::TypeID t = exprType(expr);
    if (t == sema::kUntypedIntType && sema_->types.isNumeric(expectedType)) {
        t = expectedType;
    } else if (t == sema::kUntypedFloatType && (expectedType == sema::kDoubleType || expectedType == sema::kFloatType)) {
        t = expectedType;
    } else if (t == sema::kLoopResultType && (expectedType == sema::kBoolType || expectedType == sema::kIntType)) {
        t = expectedType;
    } else if (t == sema::kEmptyArrayType && sema_->types.get(expectedType).kind == sema::TypeKind::Array) {
        t = expectedType;
    }
    if (t == sema::kUntypedIntType)   t = sema::kIntType;
    if (t == sema::kUntypedFloatType) t = sema::kDoubleType;
    if (t == sema::kLoopResultType)   t = sema::kBoolType;

    if (auto mrit = sema_->methodRefTargets.find(&expr); mrit != sema_->methodRefTargets.end()) {
        const uint8_t dst = targetReg.value_or(allocRegs(1));
        return compileMethodRef(expr, mrit->second, dst, allocOwned);
    }

    if (std::holds_alternative<frontend::BinaryExpr>(expr.node) ||
        std::holds_alternative<frontend::UnaryExpr>(expr.node)) {
        if (t == sema::kBoolType) {
            if (const auto cb = tryEvalConstBool(expr)) {
                const uint8_t dst = targetReg.value_or(allocRegs(1));
                emit(encodeABC(OpCode::LoadBool, dst, *cb ? 1u : 0u), expr.span.line);
                return dst;
            }
        } else if (sema_->types.isInteger(t)) {
            if (const auto ci = tryEvalConstInt(expr)) {
                const uint8_t dst = targetReg.value_or(allocRegs(1));
                emitIntConst(dst, *ci, expr.span.line);
                return dst;
            }
        } else if (sema_->types.isFloat(t)) {
            if (const auto cd = tryEvalConstDouble(expr)) {
                const uint8_t dst = targetReg.value_or(allocRegs(1));
                emitFloatConst(dst, *cd, expr.span.line);
                return dst;
            }
        }
    }

    if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.node)) {
        if (ident->name == "this" && outerThisCaptureSlot_) {
            const uint8_t dst = targetReg.value_or(allocRegs(1));
            emit(encodeABC(OpCode::GetField, dst, 0, *outerThisCaptureSlot_), expr.span.line);
            return dst;
        }
        if (LocalVar* var = findLocal(ident->name)) {
            if (var->isGlobalStatic) {
                const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, var->slots)));
                emitLoadGlobal(dst, var->globalSlot, var->slots, expr.span.line);
                return dst;
            }
            if (var->isBoxedCell) {
                const uint8_t w = std::max<uint8_t>(1, var->slots);
                const uint8_t dst = targetReg.value_or(allocRegs(w));
                emitCellLoad(dst, var->reg, var->type, expr.span);
                return dst;
            }
            if (var->lazyMethodSig) {
                const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, slotWidth(t))));
                return compileZeroArgCall(*var->lazyMethodSig, var->reg, dst, expr.span, true, &expr);
            }
            if (sema_->types.get(var->type).kind == sema::TypeKind::Union) {
                for (auto nit = narrowedUnionRegs_.rbegin(); nit != narrowedUnionRegs_.rend(); ++nit) {
                    if (nit->contains(ident->name)) return static_cast<uint8_t>(var->reg + 1);
                }
            }
            if (expectedType != sema::kErrorType &&
                sema_->types.get(var->type).kind == sema::TypeKind::Exceptional &&
                sema_->types.get(expectedType).kind != sema::TypeKind::Exceptional) {
                const uint8_t exSlot = static_cast<uint8_t>(
                    var->reg + slotWidth(sema_->types.get(var->type).inner));
                emit(encodeABC(OpCode::TrapExceptional, exSlot), expr.span.line);
            }
            return var->reg;
        }
        if (auto acit = activeLambdaCaptures_.find(ident->name); acit != activeLambdaCaptures_.end()) {
            if (acit->second.isBoxedCell) {
                const uint8_t w = std::max<uint8_t>(1, slotWidth(acit->second.type));
                const uint8_t dst = targetReg.value_or(allocRegs(w));
                const uint8_t saved = regTop_;
                const uint8_t cellTmp = allocRegs(1);
                emit(encodeABC(OpCode::GetField, cellTmp, 0, acit->second.slotOffset), expr.span.line);
                emitCellLoad(dst, cellTmp, acit->second.type, expr.span);
                regTop_ = saved;
                return dst;
            }
            const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, acit->second.slots)));
            if (acit->second.type == sema::kStringType) {
                emit(encodeABC(OpCode::GetFieldStr, dst, 0, acit->second.slotOffset), expr.span.line);
            } else {
                for (uint8_t s = 0; s < acit->second.slots; ++s) {
                    emit(encodeABC(OpCode::GetField, static_cast<uint8_t>(dst + s), 0,
                                   static_cast<uint8_t>(acit->second.slotOffset + s)), expr.span.line);
                }
            }
            return dst;
        }
        if (outerThisCaptureClass_) {
            if (const ClassLayout* cl = findLayout(outerThisCaptureClass_->typeId)) {
                if (auto sit = cl->staticFieldSlots.find(ident->name); sit != cl->staticFieldSlots.end()) {
                    const uint8_t w = std::max<uint8_t>(1, slotWidth(t));
                    const uint8_t dst = targetReg.value_or(allocRegs(w));
                    emitLoadGlobal(dst, sit->second, w, expr.span.line);
                    return dst;
                }
            }
            if (outerThisCaptureSlot_) {
                if (const FieldLayout* fl = findFieldLayout(outerThisCaptureClass_->typeId, ident->name)) {
                    const uint8_t saved = regTop_;
                    const uint8_t otReg = allocRegs(1);
                    emit(encodeABC(OpCode::GetField, otReg, 0, *outerThisCaptureSlot_), expr.span.line);
                    const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, fl->slots)));
                    if (fl->bitFieldIdx >= 0) {
                        emit(encodeABC(OpCode::GetBits, dst, otReg, static_cast<uint8_t>(fl->bitFieldIdx)), expr.span.line);
                    } else {
                        emit(encodeABC((fl->type == sema::kStringType ||
                                        (sema_->types.get(fl->type).kind == sema::TypeKind::Nullable && sema_->types.get(fl->type).inner == sema::kStringType) ||
                                        (sema_->types.get(fl->type).kind == sema::TypeKind::NonNull && sema_->types.get(fl->type).inner == sema::kStringType))
                                       ? OpCode::GetFieldStr : OpCode::GetField,
                                       dst, otReg, fl->slotOffset), expr.span.line);
                    }
                    if (dst >= saved + 1) regTop_ = static_cast<uint8_t>(dst + std::max<uint8_t>(1, fl->slots));
                    else regTop_ = saved;
                    return dst;
                }
            }
            if (auto eit = sema_->resolvedExternCalls.find(&expr); eit != sema_->resolvedExternCalls.end() && eit->second) {
            const auto& ext = *eit->second;
            const uint16_t extIdx = registerExternFunc(ext.name, ext.libPath, ext.returnType, ext.paramTypes);
            const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, slotWidth(t))));
            return compileExternCall(extIdx, ext.returnType, ext.paramTypes, nullptr, dst, expr.span);
        }
        const sema::MethodSig* sig = nullptr;
            if (auto it = sema_->resolvedCalls.find(&expr); it != sema_->resolvedCalls.end()) {
                sig = it->second;
            } else {
                sig = resolveZeroArgMethod(outerThisCaptureClass_->typeId, ident->name, std::nullopt, t);
            }
            if (sig && (sig->isClassManage || outerThisCaptureSlot_)) {
                const uint8_t saved = regTop_;
                std::optional<uint8_t> otRecv;
                if (!sig->isClassManage && outerThisCaptureSlot_) {
                    const uint8_t otReg = allocRegs(1);
                    emit(encodeABC(OpCode::GetField, otReg, 0, *outerThisCaptureSlot_), expr.span.line);
                    otRecv = otReg;
                }
                const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, slotWidth(t))));
                const uint8_t r = compileZeroArgCall(*sig, otRecv, dst, expr.span, true, &expr);
                regTop_ = (dst >= saved) ? static_cast<uint8_t>(dst + std::max<uint8_t>(1, slotWidth(t))) : saved;
                return r;
            }
        }
        if (currentClass_) {
            if (const ClassLayout* cl = findLayout(currentClass_->typeId)) {
                if (auto sit = cl->staticFieldSlots.find(ident->name); sit != cl->staticFieldSlots.end()) {
                    const uint8_t w = std::max<uint8_t>(1, slotWidth(t));
                    const uint8_t dst = targetReg.value_or(allocRegs(w));
                    emitLoadGlobal(dst, sit->second, w, expr.span.line);
                    return dst;
                }
            }
        }
        if (hasThisReg_ && currentClass_) {
            if (const FieldLayout* fl = findFieldLayout(currentClass_->typeId, ident->name)) {
                const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, fl->slots)));
                if (fl->bitFieldIdx >= 0) {
                    emit(encodeABC(OpCode::GetBits, dst, 0, static_cast<uint8_t>(fl->bitFieldIdx)), expr.span.line);
                } else {
                    emit(encodeABC((fl->type == sema::kStringType ||
                                    (sema_->types.get(fl->type).kind == sema::TypeKind::Nullable && sema_->types.get(fl->type).inner == sema::kStringType) ||
                                    (sema_->types.get(fl->type).kind == sema::TypeKind::NonNull && sema_->types.get(fl->type).inner == sema::kStringType))
                                   ? OpCode::GetFieldStr : OpCode::GetField,
                                   dst, 0, static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_)), expr.span.line);
                }
                return dst;
            }
        }
        if (auto eit = sema_->resolvedExternCalls.find(&expr); eit != sema_->resolvedExternCalls.end() && eit->second) {
            const auto& ext = *eit->second;
            const uint16_t extIdx = registerExternFunc(ext.name, ext.libPath, ext.returnType, ext.paramTypes);
            const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, slotWidth(t))));
            return compileExternCall(extIdx, ext.returnType, ext.paramTypes, nullptr, dst, expr.span);
        }
        const sema::MethodSig* sig = nullptr;
        if (auto it = sema_->resolvedCalls.find(&expr); it != sema_->resolvedCalls.end()) {
            sig = it->second;
        } else if (currentClass_) {
            sig = resolveZeroArgMethod(currentClass_->typeId, ident->name, std::nullopt, t);
        }
        if (sig) {
            const uint8_t dst = targetReg.value_or(allocRegs(std::max<uint8_t>(1, slotWidth(t))));
            return compileZeroArgCall(*sig, hasThisReg_ ? std::optional<uint8_t>(0) : std::nullopt, dst, expr.span, true, &expr);
        }
        if (sema_->findClassByType(t)) {
            const uint8_t dst = targetReg.value_or(allocRegs(1));
            emit(encodeABC(OpCode::LoadNull, dst), expr.span.line);
            return dst;
        }
    }

    if (const auto* grp = std::get_if<frontend::GroupingExpr>(&expr.node)) {
        return compileExpr(*grp->inner, targetReg, expectedType, allocOwned);
    }
    if (const auto* fun = std::get_if<frontend::FunExpr>(&expr.node)) {
        return compileExpr(*fun->target, targetReg, expectedType, allocOwned);
    }

    const uint8_t width = std::max<uint8_t>(1, slotWidth(t));
    const uint8_t dst = targetReg.value_or(allocRegs(width));

    return std::visit(Overloaded{
        [&](const frontend::LiteralExpr& e)      { return compileLiteral(e, dst, t, expr.span); },
        [&](const frontend::UnaryExpr& e)        { return compileUnary(expr, e, dst, expr.span); },
        [&](const frontend::BinaryExpr& e)       { return compileBinary(expr, e, dst, expectedType, expr.span); },
        [&](const frontend::CallExpr& e)         { return compileCall(e, dst, t, allocOwned, expr.span); },
        [&](const frontend::NewExpr& e) {
            if (e.arraySize) {
                const sema::TypeInfo& info = sema_->types.get(t);
                const sema::TypeID elemType = (info.kind == sema::TypeKind::Array) ? info.inner : sema::kIntType;
                const uint8_t elemSlots = std::max<uint8_t>(1, slotWidth(elemType));
                const bool isRefElem = isHeapRefType(elemType);
                const bool useArena = (arenaDepth_ > 0 && !allocOwned);
                const uint8_t flags = static_cast<uint8_t>(
                    (elemSlots & kArrSlotsMask) |
                    (elemType == sema::kStringType ? kArrFlagString : 0u) |
                    (isRefElem ? kArrFlagRef : 0u) |
                    (useArena ? kArrFlagArena : (allocOwned ? kArrFlagOwned : 0u)));
                const uint8_t savedTop = regTop_;
                const uint8_t lenReg = compileExpr(*e.arraySize, std::nullopt, sema::kIntType);
                emit(encodeABC(OpCode::NewArr, dst, lenReg, flags), expr.span.line);
                regTop_ = savedTop;
                return dst;
            }
            const sema::MethodSig* ctorSig = nullptr;
            if (auto rit = sema_->resolvedCalls.find(&expr); rit != sema_->resolvedCalls.end()) {
                ctorSig = rit->second;
            }
            const uint8_t r = compileNew(t, e.type.name, nullptr, ctorSig, dst, allocOwned, expr.span);
            if (!e.fieldInits.empty()) compileFieldInits(t, r, e.fieldInits, expr.span);
            return r;
        },
        [&](const frontend::ArrayLiteralExpr& e) { return compileArrayLiteral(e, dst, t, allocOwned, expr.span); },
        [&](const frontend::TupleExpr& e)        { return compileTupleExpr(e, dst, expectedType != sema::kErrorType ? expectedType : t, expr.span); },
        [&](const frontend::CastExpr& e)         { return compileCast(expr, e, dst, expectedType, expr.span); },
        [&](const frontend::TernaryExpr& e) {
            const uint8_t condReg = compileExpr(*e.condition, std::nullopt, sema::kBoolType);
            const size_t elseJmp = emitJump(OpCode::JmpIfFalse, condReg, expr.span.line);
            const uint8_t thenR = compileExpr(*e.thenExpr, dst, t, allocOwned);
            if (thenR != dst) emit(encodeABC(OpCode::MovN, dst, thenR, width), expr.span.line);
            const size_t endJmp = emitJump(OpCode::Jmp, 0, expr.span.line);
            patchJump(elseJmp, chunk_->code.size());
            const uint8_t elseR = compileExpr(*e.elseExpr, dst, t, allocOwned);
            if (elseR != dst) emit(encodeABC(OpCode::MovN, dst, elseR, width), expr.span.line);
            patchJump(endJmp, chunk_->code.size());
            return dst;
        },
        [&](const frontend::IndexExpr& e) {
            if (auto cit = sema_->resolvedCalls.find(&expr); cit != sema_->resolvedCalls.end() && cit->second) {
                const sema::MethodSig& sig = *cit->second;
                auto fit = sigToFuncIdx_.find(&sig);
                const bool useVirtual = sig.isEmbody || fit == sigToFuncIdx_.end() ||
                                        (!sig.isClassManage && !sig.overrideQualifier.has_value());
                if (sig.params.size() == 1 && (useVirtual || fit != sigToFuncIdx_.end())) {
                    const uint8_t savedTop = regTop_;
                    const uint8_t pW = std::max<uint8_t>(1, slotWidth(sig.params[0].type));
                    const uint8_t rW = slotWidth(sig.returnType);
                    const uint8_t callBase = allocRegs(std::max<uint8_t>(static_cast<uint8_t>(1 + pW), rW));
                    const uint8_t oReg = compileExpr(*e.object, callBase);
                    if (oReg != callBase) emit(encodeABC(OpCode::Mov, callBase, oReg), expr.span.line);
                    const uint8_t iReg = compileExpr(*e.index, static_cast<uint8_t>(callBase + 1), sig.params[0].type);
                    if (iReg != static_cast<uint8_t>(callBase + 1)) {
                        if (sig.params[0].type == sema::kStringType) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), iReg), expr.span.line);
                        else emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(callBase + 1), iReg, pW), expr.span.line);
                    }
                    if (useVirtual) {
                        const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(sig));
                        emit(encodeABx(OpCode::CallVirtual, callBase, vslot), expr.span.line);
                    } else {
                        emit(encodeABx(OpCode::Call, callBase, fit->second), expr.span.line);
                    }
                    if (rW > 0 && dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, rW), expr.span.line);
                    regTop_ = savedTop;
                    return dst;
                }
            }
            const sema::TypeID objType = exprType(*e.object);
            const sema::TypeInfo& oInfo = sema_->types.get(sema_->types.unwrapExact(objType));
            if (oInfo.kind == sema::TypeKind::BitInt) {
                const uint8_t savedTop = regTop_;
                const uint8_t objReg = compileExpr(*e.object);
                const uint8_t idxReg = compileExpr(*e.index, std::nullopt, sema::kIntType);
                const uint8_t zeroReg = allocRegs(1);
                const uint8_t limReg = allocRegs(1);
                const uint8_t cmpReg = allocRegs(1);
                emitIntConst(zeroReg, 0, expr.span.line);
                emitIntConst(limReg, static_cast<int64_t>(oInfo.bitWidth), expr.span.line);
                emit(encodeABC(OpCode::CmpLtI64, cmpReg, idxReg, zeroReg), expr.span.line);
                const size_t oobLo = emitJump(OpCode::JmpIfTrue, cmpReg, expr.span.line);
                emit(encodeABC(OpCode::CmpGeI64, cmpReg, idxReg, limReg), expr.span.line);
                const size_t oobHi = emitJump(OpCode::JmpIfTrue, cmpReg, expr.span.line);
                const size_t okJmp = emitJump(OpCode::Jmp, 0, expr.span.line);
                patchJump(oobLo, chunk_->code.size());
                patchJump(oobHi, chunk_->code.size());
                const uint8_t errReg = allocRegs(1);
                const uint16_t errK = module_.constants.addString("Bit index out of bounds for " + oInfo.name);
                emit(encodeABx(OpCode::LoadKStr, errReg, errK), expr.span.line);
                emit(encodeABC(OpCode::Throw, errReg), expr.span.line);
                patchJump(okJmp, chunk_->code.size());
                const uint8_t oneReg = allocRegs(1);
                emitIntConst(oneReg, 1, expr.span.line);
                emit(encodeABC(OpCode::ShrI64, dst, objReg, idxReg), expr.span.line);
                emit(encodeABC(OpCode::BandI64, dst, dst, oneReg), expr.span.line);
                regTop_ = savedTop;
                return dst;
            }
            if (oInfo.kind == sema::TypeKind::Tuple) {
                size_t idx = 0;
                if (const auto* lit = std::get_if<frontend::LiteralExpr>(&e.index->node)) {
                    std::from_chars(lit->value.data(), lit->value.data() + lit->value.size(), idx);
                }
                uint8_t slotOff = 0;
                for (size_t i = 0; i < idx && i < oInfo.elements.size(); ++i) {
                    slotOff = static_cast<uint8_t>(slotOff + slotWidth(oInfo.elements[i]));
                }
                const uint8_t savedTop = regTop_;
                const uint8_t tupReg = compileExpr(*e.object);
                const uint8_t w = std::max<uint8_t>(1, slotWidth(t));
                if (t == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, dst, static_cast<uint8_t>(tupReg + slotOff)), expr.span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, dst, static_cast<uint8_t>(tupReg + slotOff), w), expr.span.line);
                }
                regTop_ = savedTop;
                return dst;
            }
            const uint8_t savedTop = regTop_;
            const uint8_t arrReg = compileExpr(*e.object);
            const uint8_t idxReg = compileExpr(*e.index, std::nullopt, sema::kIntType);
            emit(encodeABC(OpCode::ArrGet, dst, arrReg, idxReg), expr.span.line);
            regTop_ = savedTop;
            return dst;
        },
        [&](const frontend::MemberExpr& e) {
            if (sema_->qualifiedBaseMember.contains(&e)) {
                const uint8_t r = compileExpr(*e.object, dst);
                if (r != dst) emit(encodeABC(OpCode::Mov, dst, r), expr.span.line);
                return dst;
            }
            const sema::TypeID objType = exprType(*e.object);
            if (sema_->types.get(objType).kind == sema::TypeKind::Lazy) {
                if (const auto* id = std::get_if<frontend::IdentExpr>(&e.object->node)) {
                    if (LocalVar* lv = findLocal(id->name); lv && (lv->lazyMethodSig || lv->lazyExpr)) {
                        if (lv->lazyMethodSig) {
                            if (e.member == "invoke") {
                                return compileZeroArgCall(*lv->lazyMethodSig, lv->reg, dst, expr.span, true);
                            }
                            if (e.member == "suppress") {
                                if (auto lit = lazyMethodSlots_.find(lv->lazyMethodSig); lit != lazyMethodSlots_.end()) {
                                    const uint8_t saved = regTop_;
                                    const uint8_t z = allocRegs(1);
                                    emit(encodeAsBx(OpCode::LoadI16, z, 0), expr.span.line);
                                    emit(encodeABx(OpCode::SetGlobal, z, lit->second.flagGlobal), expr.span.line);
                                    regTop_ = saved;
                                }
                                return dst;
                            }
                        } else if (lv->lazyExpr) {
                            if (e.member == "invoke") {
                                const sema::TypeID innerT = sema_->types.get(objType).inner;
                                const uint8_t retW = std::max<uint8_t>(1, slotWidth(innerT));
                                const uint8_t saved = regTop_;
                                uint8_t totalCapSlots = 0;
                                for (const auto& [r, w] : lv->lazyExpr->captureRegSlots) {
                                    (void)r;
                                    totalCapSlots = static_cast<uint8_t>(totalCapSlots + w);
                                }
                                const uint8_t callBase = allocRegs(std::max<uint8_t>(retW, totalCapSlots));
                                uint8_t cur = callBase;
                                for (const auto& [r, w] : lv->lazyExpr->captureRegSlots) {
                                    if (cur != r) emit(encodeABC(OpCode::MovN, cur, r, w), expr.span.line);
                                    cur = static_cast<uint8_t>(cur + w);
                                }
                                emit(encodeABx(OpCode::Call, callBase, lv->lazyExpr->funcIdx), expr.span.line);
                                if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, retW), expr.span.line);
                                regTop_ = saved;
                                return dst;
                            }
                            if (e.member == "suppress") {
                                const uint8_t saved = regTop_;
                                const uint8_t z = allocRegs(1);
                                emit(encodeAsBx(OpCode::LoadI16, z, 0), expr.span.line);
                                emit(encodeABx(OpCode::SetGlobal, z, lv->lazyExpr->flagGlobal), expr.span.line);
                                regTop_ = saved;
                                return dst;
                            }
                        }
                    }
                }
            }
            if (sema_->types.get(objType).kind == sema::TypeKind::Exceptional) {
                const sema::TypeID innerT = sema_->types.get(objType).inner;
                const uint8_t innerW = slotWidth(innerT);
                const uint8_t savedTop = regTop_;
                const uint8_t exWrapReg = compileExpr(*e.object);
                const uint8_t exSlot = static_cast<uint8_t>(exWrapReg + innerW);
                if (e.member == "hasException" || (e.member == "exception" && expectedType == sema::kBoolType)) {
                    const uint8_t zReg = allocRegs(1);
                    emit(encodeABC(OpCode::LoadNull, zReg), expr.span.line);
                    emit(encodeABC(OpCode::CmpNeI64, dst, exSlot, zReg), expr.span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (e.member == "exception") {
                    emit(encodeABC(OpCode::Mov, dst, exSlot), expr.span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (e.member == "suppress") {
                    emit(encodeABC(OpCode::FreeObj, exSlot), expr.span.line);
                    emit(encodeABC(OpCode::LoadNull, exSlot), expr.span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                emit(encodeABC(OpCode::TrapExceptional, exSlot), expr.span.line);
                if (e.member == "len" && (innerT == sema::kStringType || sema_->types.get(innerT).kind == sema::TypeKind::Array)) {
                    emit(encodeABC(innerT == sema::kStringType ? OpCode::StrLen : OpCode::ArrLen, dst, exWrapReg), expr.span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (const FieldLayout* fl = findFieldLayout(innerT, e.member)) {
                    emit(encodeABC(fl->type == sema::kStringType ? OpCode::GetFieldStr : OpCode::GetField,
                                   dst, exWrapReg, fl->slotOffset), expr.span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (auto it = sema_->resolvedCalls.find(&expr); it != sema_->resolvedCalls.end()) {
                    const uint8_t r = compileZeroArgCall(*it->second, exWrapReg, dst, expr.span, false, &expr);
                    regTop_ = savedTop;
                    return r;
                }
                regTop_ = savedTop;
                return dst;
            }
            if (sema_->types.get(objType).kind == sema::TypeKind::Union) {
                if (auto it = sema_->resolvedCalls.find(&expr); it != sema_->resolvedCalls.end()) {
                    const uint8_t savedTop = regTop_;
                    const uint8_t uReg = compileExpr(*e.object);
                    const uint8_t r = compileZeroArgCall(*it->second, static_cast<uint8_t>(uReg + 1), dst, expr.span, false);
                    regTop_ = savedTop;
                    return r;
                }
            }
            if (const ClassLayout* layout = findLayout(objType)) {
                if (auto eit = layout->enumEntrySlots.find(e.member); eit != layout->enumEntrySlots.end()) {
                    emit(encodeABx(OpCode::LoadGlobal, dst, eit->second), expr.span.line);
                    return dst;
                }
                if (auto sit = layout->staticFieldSlots.find(e.member); sit != layout->staticFieldSlots.end()) {
                    emitLoadGlobal(dst, sit->second, std::max<uint8_t>(1, slotWidth(t)), expr.span.line);
                    return dst;
                }
            }

            uint8_t extraBaseOff = 0;
            bool isQualifiedBase = false;
            const frontend::Expr* receiverExpr = e.object.get();
            if (const auto* innerMem = std::get_if<frontend::MemberExpr>(&e.object->node)) {
                if (auto qit = sema_->qualifiedBaseMember.find(innerMem); qit != sema_->qualifiedBaseMember.end()) {
                    isQualifiedBase = true;
                    receiverExpr = innerMem->object.get();
                    if (const ClassLayout* outerLay = findLayout(exprType(*receiverExpr))) {
                        if (auto oit = outerLay->baseFieldOffsets.find(qit->second); oit != outerLay->baseFieldOffsets.end()) {
                            extraBaseOff = oit->second;
                        }
                    }
                }
            } else if (const auto* idObj = std::get_if<frontend::IdentExpr>(&e.object->node)) {
                if (!findLocal(idObj->name) && hasThisReg_ && currentClass_) {
                    if (const ClassLayout* curLay = findLayout(currentClass_->typeId)) {
                        if (auto oit = curLay->baseFieldOffsets.find(objType); oit != curLay->baseFieldOffsets.end()) {
                            isQualifiedBase = true;
                            extraBaseOff = oit->second;
                            receiverExpr = nullptr;
                        }
                    }
                }
            }

            if (e.member == "len" && !sema_->resolvedCalls.contains(&expr)) {
                const sema::TypeInfo& lenObjInfo = sema_->types.get(sema_->types.unwrapExact(objType));
                if (lenObjInfo.kind == sema::TypeKind::BitInt) {
                    emitIntConst(dst, static_cast<int64_t>(lenObjInfo.bitWidth), expr.span.line);
                    return dst;
                }
                const uint8_t savedTop = regTop_;
                const uint8_t objReg = compileExpr(*e.object);
                std::optional<size_t> skipNull;
                if (e.isNullSafe) {
                    emit(encodeABC(OpCode::LoadNull, dst), expr.span.line);
                    skipNull = emitJump(OpCode::JmpIfFalse, objReg, expr.span.line);
                }
                emit(encodeABC(objType == sema::kStringType ? OpCode::StrLen : OpCode::ArrLen, dst, objReg),
                     expr.span.line);
                if (skipNull) patchJump(*skipNull, chunk_->code.size());
                regTop_ = savedTop;
                return dst;
            }
            sema::TypeID strActType = sema_->types.unwrapExact(objType);
            if (sema_->types.get(strActType).kind == sema::TypeKind::NonNull) {
                strActType = sema_->types.get(strActType).inner;
            }
            if ((e.member == "capitalize" || e.member == "trim" || e.member == "strip" ||
                 e.member == "toLowerCase" || e.member == "toUpperCase" ||
                 e.member == "isEmpty" || e.member == "isBlank") && strActType == sema::kStringType) {
                const uint8_t savedTop = regTop_;
                const uint8_t callBase = allocRegs(kStringSlots);
                const uint8_t objReg = compileExpr(*e.object, callBase, sema::kStringType, false);
                if (objReg != callBase) emit(encodeABC(OpCode::StrClone, callBase, objReg), expr.span.line);
                HostFuncId hid = HostFuncId::StringTrim;
                if (e.member == "capitalize")       hid = HostFuncId::StringCapitalize;
                else if (e.member == "toLowerCase") hid = HostFuncId::StringToLower;
                else if (e.member == "toUpperCase") hid = HostFuncId::StringToUpper;
                else if (e.member == "isEmpty")     hid = HostFuncId::StringIsEmpty;
                else if (e.member == "isBlank")     hid = HostFuncId::StringIsBlank;
                emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), expr.span.line);
                const bool retBool = (e.member == "isEmpty" || e.member == "isBlank");
                if (dst != callBase) {
                    if (retBool) emit(encodeABC(OpCode::Mov, dst, callBase), expr.span.line);
                    else         emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), expr.span.line);
                }
                regTop_ = savedTop;
                return dst;
            }
            if (e.member == "hashCode" && !sema_->resolvedCalls.contains(&expr)) {
                const uint8_t savedTop = regTop_;
                const uint8_t w = std::max<uint8_t>(1, slotWidth(objType));
                const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + w));
                const bool isStrHash = (strActType == sema::kStringType);
                emitIntConst(callBase, isStrHash ? 1 : 0, expr.span.line);
                const uint8_t vReg = compileExpr(*e.object, static_cast<uint8_t>(callBase + 1), objType, false);
                if (vReg != static_cast<uint8_t>(callBase + 1)) {
                    if (isStrHash) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), vReg), expr.span.line);
                    else emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), vReg), expr.span.line);
                }
                emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ValueHashCode)), expr.span.line);
                if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), expr.span.line);
                regTop_ = savedTop;
                return dst;
            }
            if (e.member == "toString" && !sema_->resolvedCalls.contains(&expr)) {
                const uint8_t savedTop = regTop_;
                const uint8_t vReg = compileExpr(*e.object, std::nullopt, objType, false);
                emitToString(dst, vReg, objType, expr.span.line);
                regTop_ = savedTop;
                return dst;
            }
            {
                const sema::TypeInfo& oInfo = sema_->types.get(objType);
                const sema::TypeID actObjType = (oInfo.kind == sema::TypeKind::Nullable && e.isNullSafe) ? oInfo.inner : objType;
                const sema::TypeInfo& aInfo = sema_->types.get(actObjType);
                if (aInfo.kind == sema::TypeKind::Channel || aInfo.kind == sema::TypeKind::Shared ||
                    aInfo.kind == sema::TypeKind::Incoming || aInfo.kind == sema::TypeKind::RawPointer) {
                    return compileConcurrencyCall(actObjType, e.member, e.object.get(), nullptr, dst, expr.span);
                }
            }
            if (auto it = sema_->resolvedCalls.find(&expr); it != sema_->resolvedCalls.end()) {
                const uint8_t savedTop = regTop_;
                const uint8_t objReg = it->second->isClassManage ? 0 : (receiverExpr ? compileExpr(*receiverExpr) : 0);
                std::optional<size_t> skipNull;
                if (e.isNullSafe && !it->second->isClassManage) {
                    emit(encodeABC(OpCode::LoadNull, dst), expr.span.line);
                    skipNull = emitJump(OpCode::JmpIfFalse, objReg, expr.span.line);
                }
                const uint8_t r = compileZeroArgCall(
                    *it->second,
                    it->second->isClassManage ? std::nullopt : std::optional<uint8_t>(objReg),
                    dst, expr.span, isQualifiedBase, &expr);
                if (skipNull) patchJump(*skipNull, chunk_->code.size());
                regTop_ = savedTop;
                return r;
            }
            if (e.member == "toBytes") {
                if (const sema::ClassSymbol* pCls = sema_->findClassByType(objType); pCls && pCls->isPacked) {
                    const uint8_t savedTop = regTop_;
                    const uint8_t objReg = receiverExpr ? compileExpr(*receiverExpr) : 0;
                    const uint8_t callBase = allocRegs(1);
                    emit(encodeABC(OpCode::Mov, callBase, objReg), expr.span.line);
                    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::PackedToBytes)), expr.span.line);
                    if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), expr.span.line);
                    regTop_ = savedTop;
                    return dst;
                }
            }
            if (const FieldLayout* fl = findFieldLayout(objType, e.member)) {
                const uint8_t savedTop = regTop_;
                const uint8_t objReg = receiverExpr ? compileExpr(*receiverExpr) : 0;
                std::optional<size_t> skipNull;
                if (e.isNullSafe) {
                    emit(encodeABC(OpCode::LoadNull, dst), expr.span.line);
                    skipNull = emitJump(OpCode::JmpIfFalse, objReg, expr.span.line);
                }
                const uint8_t actualOff = static_cast<uint8_t>(fl->slotOffset + extraBaseOff + (receiverExpr ? 0 : thisFieldOffset_));
                if (fl->bitFieldIdx >= 0) {
                    emit(encodeABC(OpCode::GetBits, dst, objReg, static_cast<uint8_t>(fl->bitFieldIdx)), expr.span.line);
                } else {
                    emit(encodeABC((fl->type == sema::kStringType ||
                                    (sema_->types.get(fl->type).kind == sema::TypeKind::Nullable && sema_->types.get(fl->type).inner == sema::kStringType) ||
                                    (sema_->types.get(fl->type).kind == sema::TypeKind::NonNull && sema_->types.get(fl->type).inner == sema::kStringType))
                                   ? OpCode::GetFieldStr : OpCode::GetField,
                                   dst, objReg, actualOff), expr.span.line);
                }
                if (skipNull) patchJump(*skipNull, chunk_->code.size());
                regTop_ = savedTop;
                return dst;
            }
            reportError("Unsupported member access '" + std::string(e.member) + "'", expr.span);
            return dst;
        },
        [&](const frontend::UnifierExpr& e) {
            if (auto it = sema_->resolvedCalls.find(&expr); it != sema_->resolvedCalls.end()) {
                std::optional<uint8_t> recv = hasThisReg_ ? std::optional<uint8_t>(0) : std::nullopt;
                if (const auto* mem = std::get_if<frontend::MemberExpr>(&e.target->node)) {
                    recv = compileExpr(*mem->object);
                }
                return compileZeroArgCall(*it->second, recv, dst, expr.span, false, &expr);
            }
            reportError("Cannot resolve unifier call", expr.span);
            return dst;
        },
        [&](const frontend::CopyExpr& e)            { return compileCopyExpr(e, dst, allocOwned, expr.span); },
        [&](const frontend::WaitExpr& e) {
            const uint8_t savedTop = regTop_;
            const uint8_t opReg = compileExpr(*e.operand);
            const bool isTemp = (opReg >= savedTop);
            const uint8_t callBase = allocRegs(std::max<uint8_t>(1, width));
            emit(encodeABC(OpCode::Mov, callBase, opReg), expr.span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingWait)), expr.span.line);
            if (width > 0 && dst != callBase) {
                emit(encodeABC(OpCode::MovN, dst, callBase, width), expr.span.line);
            }
            if (isTemp) {
                const uint8_t freeBase = allocRegs(1);
                emit(encodeABC(OpCode::Mov, freeBase, opReg), expr.span.line);
                emit(encodeABx(OpCode::HostCall, freeBase, static_cast<uint16_t>(HostFuncId::IncomingFree)), expr.span.line);
            }
            regTop_ = savedTop;
            return dst;
        },
        [&](const frontend::LambdaExpr& e)          { return compileLambdaExpr(e, dst, allocOwned, expr.span); },
        [&](const frontend::ExceptionalWrapExpr& e) { return compileExceptionalWrap(e, dst, expectedType, expr.span); },
        [&](const frontend::CascadeExpr& e)         { return compileCascade(expr, e, dst, t, allocOwned, expr.span); },
        [&](const frontend::BuiltinOpExpr& e) {
            if (e.opName == "sizeOf") {
                if (auto cit = sema_->constIntValues.find(&expr); cit != sema_->constIntValues.end()) {
                    emitIntConst(dst, cit->second, expr.span.line);
                    return dst;
                }
            } else if (e.opName == "nameOf") {
                const uint16_t kIdx = module_.constants.addString(std::string(e.target));
                emit(encodeABx(OpCode::LoadKStr, dst, kIdx), expr.span.line);
                return dst;
            } else if (e.opName == "classOf") {
                sema::TypeID tid = sema::kErrorType;
                if (auto bit = sema_->builtinTypeTargets.find(&expr); bit != sema_->builtinTypeTargets.end()) {
                    tid = bit->second;
                } else if (auto found = sema_->types.lookupByName(e.target)) {
                    tid = *found;
                }
                const uint32_t handleVal = isProcessorCompile_ ? tid : getOrRegisterReflectType(tid);
                emitIntConst(dst, static_cast<int64_t>(handleVal), expr.span.line);
                return dst;
            }
            emitIntConst(dst, 0, expr.span.line);
            return dst;
        },
        [&](const frontend::WhenExpr& e) {
            return compileWhen(*e.subject, e.branches, dst, t, true, expr.span);
        },
        [&](const frontend::LoopExpr& e) {
            const uint8_t cntReg = allocRegs(1);
            if (const auto* w = std::get_if<frontend::WhileStmt>(&e.loop->node))         compileWhileStmt(*w, cntReg);
            else if (const auto* dw = std::get_if<frontend::DoWhileStmt>(&e.loop->node)) compileDoWhileStmt(*dw, cntReg);
            else if (const auto* fc = std::get_if<frontend::ForCStmt>(&e.loop->node))    compileForCStmt(*fc, cntReg);
            else if (const auto* fi = std::get_if<frontend::ForInStmt>(&e.loop->node))   compileForInStmt(*fi, cntReg);
            if (t == sema::kBoolType) {
                const uint8_t zeroReg = allocRegs(1);
                emit(encodeAsBx(OpCode::LoadI16, zeroReg, 0), expr.span.line);
                emit(encodeABC(OpCode::CmpGtI64, dst, cntReg, zeroReg), expr.span.line);
            } else {
                emit(encodeABC(OpCode::Mov, dst, cntReg), expr.span.line);
            }
            return dst;
        },
        [&](const auto&) {
            std::string extra = "variant=" + std::to_string(expr.node.index());
            if (const auto* id = std::get_if<frontend::IdentExpr>(&expr.node)) {
                extra += " ident='" + std::string(id->name) + "'";
            }
            reportError("Expression kind not yet implemented in VM (" + extra + ")", expr.span);
            return dst;
        }
    }, expr.node);
}

uint8_t Compiler::compileLiteral(const frontend::LiteralExpr& expr,
                                 uint8_t dst,
                                 sema::TypeID targetType,
                                 core::Span span) {
    switch (expr.kind) {
        case frontend::TokenKind::IntLiteral: {
            const int64_t val = parseIntLexeme(expr.value);
            if (targetType == sema::kDoubleType || targetType == sema::kFloatType) {
                emitFloatConst(dst, static_cast<double>(val), span.line);
            } else {
                emitIntConst(dst, val, span.line);
            }
            return dst;
        }
        case frontend::TokenKind::FloatLiteral:
            emitFloatConst(dst, parseFloatLexeme(expr.value), span.line);
            return dst;
        case frontend::TokenKind::StringLiteral: {
            const uint16_t kIdx = module_.constants.addString(unescapeStringLexeme(expr.value));
            emit(encodeABx(OpCode::LoadKStr, dst, kIdx), span.line);
            return dst;
        }
        case frontend::TokenKind::KwTrue:
            emit(encodeABC(OpCode::LoadBool, dst, 1), span.line);
            return dst;
        case frontend::TokenKind::KwFalse:
            emit(encodeABC(OpCode::LoadBool, dst, 0), span.line);
            return dst;
        case frontend::TokenKind::KwNull:
            emit(encodeABC(OpCode::LoadNull, dst), span.line);
            return dst;
        default:
            return dst;
    }
}

uint8_t Compiler::compileUnary(const frontend::Expr& exprNode, const frontend::UnaryExpr& expr, uint8_t dst, core::Span span) {
    const sema::TypeID t = exprType(*expr.operand);
    const bool isFloat = sema_->types.isFloat(t);

    if (auto cit = sema_->resolvedCalls.find(&exprNode); cit != sema_->resolvedCalls.end() && cit->second) {
        const sema::MethodSig& sig = *cit->second;
        auto fit = sigToFuncIdx_.find(&sig);
        const bool useVirtual = sig.isEmbody || fit == sigToFuncIdx_.end() ||
                                (!sig.isClassManage && !sig.overrideQualifier.has_value());
        if (sig.params.empty() && (useVirtual || fit != sigToFuncIdx_.end())) {
            const uint8_t savedTop = regTop_;
            const uint8_t rW = slotWidth(sig.returnType);
            const uint8_t callBase = allocRegs(std::max<uint8_t>(1, rW));
            const uint8_t opReg = compileExpr(*expr.operand, callBase);
            if (opReg != callBase) emit(encodeABC(OpCode::Mov, callBase, opReg), span.line);
            if (useVirtual) {
                const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(sig));
                emit(encodeABx(OpCode::CallVirtual, callBase, vslot), span.line);
            } else {
                emit(encodeABx(OpCode::Call, callBase, fit->second), span.line);
            }
            if (rW > 0 && dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, rW), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (expr.op == frontend::TokenKind::PlusPlus || expr.op == frontend::TokenKind::MinusMinus) {
        const uint8_t savedTop = regTop_;
        const uint8_t oneReg = allocRegs(1);
        if (isFloat) emitFloatConst(oneReg, 1.0, span.line);
        else         emit(encodeAsBx(OpCode::LoadI16, oneReg, 1), span.line);

        const OpCode op = (expr.op == frontend::TokenKind::PlusPlus)
            ? (isFloat ? OpCode::AddF64 : OpCode::AddI64)
            : (isFloat ? OpCode::SubF64 : OpCode::SubI64);

        if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.operand->node)) {
            if (LocalVar* var = findLocal(ident->name)) {
                if (var->isGlobalStatic) {
                    const uint8_t cur = allocRegs(1);
                    emit(encodeABx(OpCode::LoadGlobal, cur, var->globalSlot), span.line);
                    if (expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                    emit(encodeABC(op, cur, cur, oneReg), span.line);
                    emit(encodeABx(OpCode::SetGlobal, cur, var->globalSlot), span.line);
                    if (!expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (var->isBoxedCell) {
                    const uint8_t cur = allocRegs(1);
                    emitCellLoad(cur, var->reg, var->type, span);
                    if (expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                    emit(encodeABC(op, cur, cur, oneReg), span.line);
                    emitCellStore(var->reg, var->type, cur, span);
                    if (!expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                const uint8_t vreg = var->reg;
                if (expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, vreg), span.line);
                emit(encodeABC(op, vreg, vreg, oneReg), span.line);
                if (!expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, vreg), span.line);
                regTop_ = savedTop;
                return dst;
            }
            if (auto acit = activeLambdaCaptures_.find(ident->name); acit != activeLambdaCaptures_.end() && acit->second.isBoxedCell) {
                const uint8_t cellTmp = allocRegs(1);
                const uint8_t cur = allocRegs(1);
                emit(encodeABC(OpCode::GetField, cellTmp, 0, acit->second.slotOffset), span.line);
                emitCellLoad(cur, cellTmp, acit->second.type, span);
                if (expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                emit(encodeABC(op, cur, cur, oneReg), span.line);
                emitCellStore(cellTmp, acit->second.type, cur, span);
                if (!expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                regTop_ = savedTop;
                return dst;
            }
            if (hasThisReg_ && currentClass_) {
                if (const FieldLayout* fl = findFieldLayout(currentClass_->typeId, ident->name)) {
                    const uint8_t cur = allocRegs(1);
                    emit(encodeABC(OpCode::GetField, cur, 0, static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_)), span.line);
                    if (expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                    emit(encodeABC(op, cur, cur, oneReg), span.line);
                    emit(encodeABC(OpCode::SetField, 0, cur, static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_)), span.line);
                    if (!expr.isPostfix) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
            }
        }
        reportError("Unsupported increment/decrement target", span);
        regTop_ = savedTop;
        return dst;
    }

    const uint8_t operandReg = compileExpr(*expr.operand);
    if (expr.op == frontend::TokenKind::Bang) {
        emit(encodeABC(OpCode::NotBool, dst, operandReg), span.line);
    } else if (expr.op == frontend::TokenKind::Minus) {
        emit(encodeABC(isFloat ? OpCode::NegF64 : OpCode::NegI64, dst, operandReg), span.line);
    }
    return dst;
}

uint8_t Compiler::compileBinary(const frontend::Expr& exprNode,
                                const frontend::BinaryExpr& expr,
                                uint8_t dst,
                                sema::TypeID expectedType,
                                core::Span span) {
    using frontend::TokenKind;

    if (expr.op == TokenKind::Assign) {
        if (auto pit = sema_->phaseTransitions.find(&expr); pit != sema_->phaseTransitions.end()) {
            emit(encodeABC(OpCode::PhaseSet, 0, static_cast<uint8_t>(pit->second)), span.line);
            return dst;
        }
        if (const auto* idxExpr = std::get_if<frontend::IndexExpr>(&expr.left->node)) {
            if (auto cit = sema_->resolvedCalls.find(&exprNode); cit != sema_->resolvedCalls.end() && cit->second) {
                const sema::MethodSig& sig = *cit->second;
                auto fit = sigToFuncIdx_.find(&sig);
                const bool useVirtual = sig.isEmbody || fit == sigToFuncIdx_.end() ||
                                        (!sig.isClassManage && !sig.overrideQualifier.has_value());
                if (sig.params.size() == 2 && (useVirtual || fit != sigToFuncIdx_.end())) {
                    const uint8_t savedTop = regTop_;
                    const uint8_t kW = std::max<uint8_t>(1, slotWidth(sig.params[0].type));
                    const uint8_t vW = std::max<uint8_t>(1, slotWidth(sig.params[1].type));
                    const uint8_t rW = slotWidth(sig.returnType);
                    const uint8_t callBase = allocRegs(std::max<uint8_t>(static_cast<uint8_t>(1 + kW + vW), rW));
                    const uint8_t oReg = compileExpr(*idxExpr->object, callBase);
                    if (oReg != callBase) emit(encodeABC(OpCode::Mov, callBase, oReg), span.line);
                    const uint8_t kReg = compileExpr(*idxExpr->index, static_cast<uint8_t>(callBase + 1), sig.params[0].type);
                    if (kReg != static_cast<uint8_t>(callBase + 1)) {
                        if (sig.params[0].type == sema::kStringType) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), kReg), span.line);
                        else emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(callBase + 1), kReg, kW), span.line);
                    }
                    const uint8_t vSlot = static_cast<uint8_t>(callBase + 1 + kW);
                    const uint8_t vReg = compileExpr(*expr.right, vSlot, sig.params[1].type);
                    if (vReg != vSlot) {
                        if (sig.params[1].type == sema::kStringType) emit(encodeABC(OpCode::StrClone, vSlot, vReg), span.line);
                        else emit(encodeABC(OpCode::MovN, vSlot, vReg, vW), span.line);
                    }
                    if (useVirtual) {
                        const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(sig));
                        emit(encodeABx(OpCode::CallVirtual, callBase, vslot), span.line);
                    } else {
                        emit(encodeABx(OpCode::Call, callBase, fit->second), span.line);
                    }
                    if (rW > 0 && dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, rW), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
            }
            const uint8_t savedTop = regTop_;
            const sema::TypeID objType = exprType(*idxExpr->object);
            const sema::TypeInfo& objInfo = sema_->types.get(sema_->types.unwrapExact(objType));
            if (objInfo.kind == sema::TypeKind::BitInt) {
                const uint8_t objReg = compileExpr(*idxExpr->object);
                const uint8_t idxReg = compileExpr(*idxExpr->index, std::nullopt, sema::kIntType);
                const uint8_t valReg = compileExpr(*expr.right, std::nullopt, sema::kIntType);
                const uint8_t zeroReg = allocRegs(1);
                const uint8_t limReg = allocRegs(1);
                const uint8_t cmpReg = allocRegs(1);
                emitIntConst(zeroReg, 0, span.line);
                emitIntConst(limReg, static_cast<int64_t>(objInfo.bitWidth), span.line);
                emit(encodeABC(OpCode::CmpLtI64, cmpReg, idxReg, zeroReg), span.line);
                const size_t oobLo = emitJump(OpCode::JmpIfTrue, cmpReg, span.line);
                emit(encodeABC(OpCode::CmpGeI64, cmpReg, idxReg, limReg), span.line);
                const size_t oobHi = emitJump(OpCode::JmpIfTrue, cmpReg, span.line);
                const size_t okJmp = emitJump(OpCode::Jmp, 0, span.line);
                patchJump(oobLo, chunk_->code.size());
                patchJump(oobHi, chunk_->code.size());
                const uint8_t errReg = allocRegs(1);
                const uint16_t errK = module_.constants.addString("Bit index out of bounds for " + objInfo.name);
                emit(encodeABx(OpCode::LoadKStr, errReg, errK), span.line);
                emit(encodeABC(OpCode::Throw, errReg), span.line);
                patchJump(okJmp, chunk_->code.size());

                const uint8_t oneReg = allocRegs(1);
                const uint8_t maskReg = allocRegs(1);
                const uint8_t curBitReg = allocRegs(1);
                const uint8_t newBitReg = allocRegs(1);
                const uint8_t resReg = allocRegs(1);
                emitIntConst(oneReg, 1, span.line);
                emit(encodeABC(OpCode::ShlI64, maskReg, oneReg, idxReg), span.line);
                emit(encodeABC(OpCode::BandI64, curBitReg, objReg, maskReg), span.line);
                emit(encodeABC(OpCode::SubI64, resReg, objReg, curBitReg), span.line);
                emit(encodeABC(OpCode::BandI64, newBitReg, valReg, oneReg), span.line);
                emit(encodeABC(OpCode::ShlI64, newBitReg, newBitReg, idxReg), span.line);
                emit(encodeABC(OpCode::BorI64, resReg, resReg, newBitReg), span.line);
                emitBitIntNormalize(resReg, objType, span.line);

                if (const auto* id = std::get_if<frontend::IdentExpr>(&idxExpr->object->node)) {
                    if (LocalVar* lv = findLocal(id->name)) {
                        emit(encodeABC(OpCode::Mov, lv->reg, resReg), span.line);
                    } else if (hasThisReg_ && currentClass_) {
                        if (const FieldLayout* fl = findFieldLayout(currentClass_->typeId, id->name)) {
                            if (fl->bitFieldIdx >= 0) {
                                emit(encodeABC(OpCode::SetBits, 0, resReg, static_cast<uint8_t>(fl->bitFieldIdx)), span.line);
                            } else {
                                emit(encodeABC(OpCode::SetField, 0, resReg, static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_)), span.line);
                            }
                        }
                    }
                } else if (const auto* mem = std::get_if<frontend::MemberExpr>(&idxExpr->object->node)) {
                    const sema::TypeID recvType = exprType(*mem->object);
                    if (const FieldLayout* fl = findFieldLayout(recvType, mem->member)) {
                        const uint8_t recvReg = compileExpr(*mem->object);
                        if (fl->bitFieldIdx >= 0) {
                            emit(encodeABC(OpCode::SetBits, recvReg, resReg, static_cast<uint8_t>(fl->bitFieldIdx)), span.line);
                        } else {
                            emit(encodeABC(OpCode::SetField, recvReg, resReg, static_cast<uint8_t>(fl->slotOffset)), span.line);
                        }
                    }
                }
                if (dst != resReg) emit(encodeABC(OpCode::Mov, dst, resReg), span.line);
                regTop_ = savedTop;
                return dst;
            }
            const sema::TypeID elemType = exprType(*expr.left);
            const uint8_t arrReg = compileExpr(*idxExpr->object);
            const uint8_t idxReg = compileExpr(*idxExpr->index, std::nullopt, sema::kIntType);
            const uint8_t valReg = compileExpr(*expr.right, std::nullopt, elemType, false);
            emit(encodeABC(OpCode::ArrSet, arrReg, idxReg, valReg), span.line);
            if (elemType == sema::kStringType && valReg >= savedTop) {
                emit(encodeABC(OpCode::StrFree, valReg), span.line);
            }
            regTop_ = savedTop;
            return dst;
        }

        if (const auto* memExpr = std::get_if<frontend::MemberExpr>(&expr.left->node)) {
            const sema::TypeID objType = exprType(*memExpr->object);
            if (const ClassLayout* cl = findLayout(objType)) {
                if (auto sit = cl->staticFieldSlots.find(memExpr->member); sit != cl->staticFieldSlots.end()) {
                    const uint8_t savedTop = regTop_;
                    const sema::TypeID ft = exprType(*expr.left);
                    const uint8_t valReg = compileExpr(*expr.right, std::nullopt, ft, false);
                    emitSetGlobal(valReg, sit->second, std::max<uint8_t>(1, slotWidth(ft)), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
            }
            if (const FieldLayout* fl = findFieldLayout(objType, memExpr->member)) {
                const uint8_t savedTop = regTop_;
                const uint8_t objReg = compileExpr(*memExpr->object);
                const auto* fCls = sema_->findClassByType(fl->type);
                const bool fieldOwned =
                    (fl->decl && (fl->decl->memoryColor == frontend::TokenKind::KwScoped ||
                                  fl->decl->memoryColor == frontend::TokenKind::KwManual)) ||
                    (fCls && (fCls->classMemoryColor == sema::MemoryColor::Scoped ||
                              fCls->classMemoryColor == sema::MemoryColor::Manual));
                const uint8_t valReg = compileExpr(*expr.right, std::nullopt, fl->type, fieldOwned);
                const bool isScopedField = (fl->decl && fl->decl->memoryColor == frontend::TokenKind::KwScoped) ||
                                           (fCls && fCls->classMemoryColor == sema::MemoryColor::Scoped);
                if (fl->bitFieldIdx >= 0) {
                    emit(encodeABC(OpCode::SetBits, objReg, valReg, static_cast<uint8_t>(fl->bitFieldIdx)), span.line);
                } else if (fl->type == sema::kStringType ||
                           (sema_->types.get(fl->type).kind == sema::TypeKind::Nullable && sema_->types.get(fl->type).inner == sema::kStringType) ||
                           (sema_->types.get(fl->type).kind == sema::TypeKind::NonNull && sema_->types.get(fl->type).inner == sema::kStringType)) {
                    emit(encodeABC(OpCode::SetFieldStr, objReg, valReg, fl->slotOffset), span.line);
                    if (valReg >= savedTop) emit(encodeABC(OpCode::StrFree, valReg), span.line);
                } else {
                    if (isScopedField && isHeapRefType(fl->type)) {
                        const uint8_t oldReg = allocRegs(1);
                        emit(encodeABC(OpCode::GetField, oldReg, objReg, fl->slotOffset), span.line);
                        emitDestroyAndFree(oldReg, fl->type, span.line);
                    }
                    emit(encodeABC(OpCode::SetField, objReg, valReg, fl->slotOffset), span.line);
                    if (fieldOwned && isHeapRefType(fl->type)) {
                        if (const auto* rhsId = std::get_if<frontend::IdentExpr>(&expr.right->node)) {
                            if (LocalVar* rhsLv = findLocal(rhsId->name); rhsLv && rhsLv->isOwnedHeap) {
                                emit(encodeABC(OpCode::LoadNull, rhsLv->reg), span.line);
                            }
                        }
                    }
                }
                regTop_ = savedTop;
                return dst;
            }
        }

        const auto* ident = std::get_if<frontend::IdentExpr>(&expr.left->node);
        if (!ident) {
            reportError("Unsupported assignment target", span);
            return dst;
        }

        if (LocalVar* existing = findLocal(ident->name)) {
            const LocalVar varCopy = *existing;
            if (varCopy.isBoxedCell) {
                const uint8_t savedTop = regTop_;
                const uint8_t w = std::max<uint8_t>(1, slotWidth(varCopy.type));
                const uint8_t tmp = allocRegs(w);
                const uint8_t r = compileExpr(*expr.right, tmp, varCopy.type, false);
                emitCellStore(varCopy.reg, varCopy.type, r, span);
                if (dst != r) emit(encodeABC(OpCode::MovN, dst, r, w), span.line);
                if (varCopy.type == sema::kStringType && r >= savedTop) emit(encodeABC(OpCode::StrFree, r), span.line);
                regTop_ = savedTop;
                return dst;
            }
            if (varCopy.isGlobalStatic) {
                const uint8_t savedTop = regTop_;
                const uint8_t r = compileExpr(*expr.right, std::nullopt, varCopy.type, false);
                emitSetGlobal(r, varCopy.globalSlot, varCopy.slots, span.line);
                if (dst != r) emit(encodeABC(OpCode::MovN, dst, r, varCopy.slots), span.line);
                regTop_ = savedTop;
                return dst;
            }
            if (varCopy.isOwnedHeap || varCopy.isOwnedConcurrency) {
                if (const auto* rhsId = std::get_if<frontend::IdentExpr>(&expr.right->node);
                    rhsId && rhsId->name == varCopy.name) {
                    return varCopy.reg;
                }
            }
            if (varCopy.type == sema::kStringType) {
                emit(encodeABC(OpCode::StrFree, varCopy.reg), span.line);
            } else if (sema_->types.get(varCopy.type).kind == sema::TypeKind::Exceptional) {
                emit(encodeABC(OpCode::FreeObj, static_cast<uint8_t>(varCopy.reg + varCopy.slots - 1)), span.line);
                if (sema_->types.get(varCopy.type).inner == sema::kStringType) {
                    emit(encodeABC(OpCode::StrFree, varCopy.reg), span.line);
                }
            } else if (varCopy.isOwnedHeap) {
                emitDestroyAndFree(varCopy.reg, varCopy.type, span.line);
            }
            const bool deferConcurrencyFree = varCopy.isOwnedConcurrency;
            const uint8_t savedTop = regTop_;
            if (sema_->arenaEscapeMoves.contains(expr.right.get())) {
                const uint8_t srcReg = compileExpr(*expr.right);
                if (deferConcurrencyFree && srcReg != varCopy.reg) {
                    const uint8_t cmpReg = allocRegs(1);
                    emit(encodeABC(OpCode::CmpEqI64, cmpReg, varCopy.reg, srcReg), span.line);
                    const size_t skipFree = emitJump(OpCode::JmpIfTrue, cmpReg, span.line);
                    const auto ck = sema_->types.get(varCopy.type).kind;
                    HostFuncId freeId = HostFuncId::ChannelFree;
                    if (ck == sema::TypeKind::Shared)        freeId = HostFuncId::SharedFree;
                    else if (ck == sema::TypeKind::Incoming) freeId = HostFuncId::IncomingFree;
                    emit(encodeABx(OpCode::HostCall, varCopy.reg, static_cast<uint16_t>(freeId)), span.line);
                    patchJump(skipFree, chunk_->code.size());
                }
                const uint8_t dstIsOwned = (varCopy.isOwnedHeap || varCopy.isManualHeap) ? 1u : 0u;
                emit(encodeABC(OpCode::PromoteArenaObj, varCopy.reg, srcReg, dstIsOwned), span.line);
                if (const auto* rhsId = std::get_if<frontend::IdentExpr>(&expr.right->node)) {
                    if (LocalVar* rhsLv = findLocal(rhsId->name); rhsLv && rhsLv->reg != varCopy.reg) {
                        emit(encodeABC(OpCode::LoadNull, rhsLv->reg), span.line);
                    }
                }
            } else {
                const sema::TypeID rhsT = exprType(*expr.right);
                const bool needBox = (sema_->types.get(varCopy.type).kind == sema::TypeKind::Union &&
                                      sema_->types.get(rhsT).kind != sema::TypeKind::Union) ||
                                     (sema_->types.get(varCopy.type).kind == sema::TypeKind::Exceptional &&
                                      sema_->types.get(rhsT).kind != sema::TypeKind::Exceptional) ||
                                     (sema_->types.get(varCopy.type).kind != sema::TypeKind::Exceptional &&
                                      sema_->types.get(rhsT).kind == sema::TypeKind::Exceptional) ||
                                     needsPrimitiveBoxing(varCopy.type, rhsT);
                const sema::ClassSymbol* rhsFrameCls = sema_->findClassByType(varCopy.type);
                const bool isFrameVar = rhsFrameCls && rhsFrameCls->isFrame;
                if (isFrameVar) {
                    if (const auto* rhsId = std::get_if<frontend::IdentExpr>(&expr.right->node);
                        rhsId && rhsId->name == varCopy.name) {
                        regTop_ = savedTop;
                        return varCopy.reg;
                    }
                }
                const std::optional<uint8_t> targetHint =
                    (needBox || deferConcurrencyFree) ? std::nullopt : std::optional<uint8_t>(varCopy.reg);
                const uint8_t rhsReg = compileExpr(*expr.right, targetHint, varCopy.type, varCopy.isOwnedHeap);
                if (deferConcurrencyFree && rhsReg != varCopy.reg) {
                    const uint8_t cmpReg = allocRegs(1);
                    emit(encodeABC(OpCode::CmpEqI64, cmpReg, varCopy.reg, rhsReg), span.line);
                    const size_t skipFree = emitJump(OpCode::JmpIfTrue, cmpReg, span.line);
                    const auto ck = sema_->types.get(varCopy.type).kind;
                    HostFuncId freeId = HostFuncId::ChannelFree;
                    if (ck == sema::TypeKind::Shared)        freeId = HostFuncId::SharedFree;
                    else if (ck == sema::TypeKind::Incoming) freeId = HostFuncId::IncomingFree;
                    emit(encodeABx(OpCode::HostCall, varCopy.reg, static_cast<uint16_t>(freeId)), span.line);
                    patchJump(skipFree, chunk_->code.size());
                }
                if (needBox) {
                    emitBoxValueIfNeeded(varCopy.reg, varCopy.type, rhsReg, rhsT, span.line);
                } else if (rhsReg != varCopy.reg) {
                    if (isFrameVar) {
                        emitFrameClone(varCopy.reg, rhsReg, varCopy.type, varCopy.isOwnedHeap, span.line);
                    } else if (varCopy.type == sema::kStringType) {
                        emit(encodeABC(OpCode::StrClone, varCopy.reg, rhsReg), span.line);
                    } else {
                        emit(encodeABC(OpCode::MovN, varCopy.reg, rhsReg, varCopy.slots), span.line);
                    }
                }
                if ((varCopy.isOwnedHeap || varCopy.isOwnedConcurrency) && !isFrameVar) {
                    if (const auto* rhsId = std::get_if<frontend::IdentExpr>(&expr.right->node)) {
                        if (LocalVar* rhsLv = findLocal(rhsId->name);
                            rhsLv && rhsLv->reg != varCopy.reg &&
                            (rhsLv->isOwnedHeap || rhsLv->isOwnedConcurrency)) {
                            emit(encodeABC(OpCode::LoadNull, rhsLv->reg), span.line);
                        }
                    }
                }
            }
            emitBitIntNormalize(varCopy.reg, varCopy.type, span.line);
            regTop_ = savedTop;
            return varCopy.reg;
        }

        if (auto acit = activeLambdaCaptures_.find(ident->name); acit != activeLambdaCaptures_.end() && acit->second.isBoxedCell) {
            const uint8_t savedTop = regTop_;
            const uint8_t w = std::max<uint8_t>(1, slotWidth(acit->second.type));
            const uint8_t cellTmp = allocRegs(1);
            emit(encodeABC(OpCode::GetField, cellTmp, 0, acit->second.slotOffset), span.line);
            const uint8_t tmp = allocRegs(w);
            const uint8_t r = compileExpr(*expr.right, tmp, acit->second.type, false);
            emitCellStore(cellTmp, acit->second.type, r, span);
            if (dst != r) emit(encodeABC(OpCode::MovN, dst, r, w), span.line);
            if (acit->second.type == sema::kStringType && r >= savedTop) emit(encodeABC(OpCode::StrFree, r), span.line);
            regTop_ = savedTop;
            return dst;
        }

        if (currentClass_) {
            if (const ClassLayout* cl = findLayout(currentClass_->typeId)) {
                if (auto sit = cl->staticFieldSlots.find(ident->name); sit != cl->staticFieldSlots.end()) {
                    const uint8_t savedTop = regTop_;
                    const sema::TypeID ft = exprType(*expr.left);
                    const uint8_t valReg = compileExpr(*expr.right, std::nullopt, ft, false);
                    emitSetGlobal(valReg, sit->second, std::max<uint8_t>(1, slotWidth(ft)), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
            }
        }
                if (hasThisReg_ && currentClass_) {
            if (const FieldLayout* fl = findFieldLayout(currentClass_->typeId, ident->name)) {
                const uint8_t savedTop = regTop_;
                const auto* fCls = sema_->findClassByType(fl->type);
                const bool fieldOwned =
                    (fl->decl && (fl->decl->memoryColor == frontend::TokenKind::KwScoped ||
                                  fl->decl->memoryColor == frontend::TokenKind::KwManual)) ||
                    (fCls && (fCls->classMemoryColor == sema::MemoryColor::Scoped ||
                              fCls->classMemoryColor == sema::MemoryColor::Manual));
                const uint8_t valReg = compileExpr(*expr.right, std::nullopt, fl->type, fieldOwned);
                const bool isScopedField = (fl->decl && fl->decl->memoryColor == frontend::TokenKind::KwScoped) ||
                                           (fCls && fCls->classMemoryColor == sema::MemoryColor::Scoped);
                const uint8_t actualOff = static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_);
                if (fl->type == sema::kStringType ||
                    (sema_->types.get(fl->type).kind == sema::TypeKind::Nullable && sema_->types.get(fl->type).inner == sema::kStringType) ||
                    (sema_->types.get(fl->type).kind == sema::TypeKind::NonNull && sema_->types.get(fl->type).inner == sema::kStringType)) {
                    emit(encodeABC(OpCode::SetFieldStr, 0, valReg, actualOff), span.line);
                    if (valReg >= savedTop) emit(encodeABC(OpCode::StrFree, valReg), span.line);
                } else {
                    const auto* rhsId = std::get_if<frontend::IdentExpr>(&expr.right->node);
                    const bool isSelfAssign = rhsId && !findLocal(rhsId->name) && rhsId->name == ident->name;
                    if (isScopedField && isHeapRefType(fl->type) && !isSelfAssign) {
                        const uint8_t oldReg = allocRegs(1);
                        emit(encodeABC(OpCode::GetField, oldReg, 0, actualOff), span.line);
                        emitDestroyAndFree(oldReg, fl->type, span.line);
                    }
                    emitBitIntNormalize(valReg, fl->type, span.line);
                    emit(encodeABC(OpCode::SetField, 0, valReg, actualOff), span.line);
                    if (fieldOwned && isHeapRefType(fl->type) && rhsId) {
                        if (LocalVar* rhsLv = findLocal(rhsId->name); rhsLv && rhsLv->isOwnedHeap) {
                            emit(encodeABC(OpCode::LoadNull, rhsLv->reg), span.line);
                        }
                    }
                }
                regTop_ = savedTop;
                return dst;
            }
        }

        sema::TypeID inferred = exprType(*expr.left);
        if (inferred == sema::kUntypedIntType)   inferred = sema::kIntType;
        if (inferred == sema::kUntypedFloatType) inferred = sema::kDoubleType;
        if (inferred == sema::kLoopResultType)   inferred = sema::kBoolType;

        const bool isOwned = isHeapRefType(inferred) && currentMethod_ && currentMethod_->isNoGc;
        LocalVar& varRef = declareLocal(ident->name, inferred, isOwned);
        if (sema_->types.get(inferred).kind == sema::TypeKind::Lazy) {
            if (auto rit = sema_->resolvedCalls.find(expr.right.get());
                rit != sema_->resolvedCalls.end() && rit->second && rit->second->isLazy) {
                varRef.lazyMethodSig = rit->second;
                if (const auto* mem = std::get_if<frontend::MemberExpr>(&expr.right->node)) {
                    const uint8_t rReg = compileExpr(*mem->object, varRef.reg);
                    if (rReg != varRef.reg) emit(encodeABC(OpCode::Mov, varRef.reg, rReg), span.line);
                } else if (hasThisReg_) {
                    emit(encodeABC(OpCode::Mov, varRef.reg, 0), span.line);
                }
                return varRef.reg;
            }
        }
        const LocalVar varCopy = varRef;

        const uint8_t savedTop = regTop_;
        const uint8_t rhsReg = compileExpr(*expr.right, varCopy.reg, varCopy.type, isOwned);
        if (rhsReg != varCopy.reg) {
            if (varCopy.type == sema::kStringType) {
                emit(encodeABC(OpCode::StrClone, varCopy.reg, rhsReg), span.line);
            } else {
                emit(encodeABC(OpCode::MovN, varCopy.reg, rhsReg, varCopy.slots), span.line);
            }
        }
        regTop_ = savedTop;
        return varCopy.reg;
    }

    if (expr.op == TokenKind::QuestionQuestion) {
        const sema::TypeID lhsType = exprType(*expr.left);
        const auto& lhsInfo = sema_->types.get(lhsType);
        if (lhsInfo.kind == sema::TypeKind::Exceptional) {
            const sema::TypeID resType = lhsInfo.inner;
            const uint8_t innerW = std::max<uint8_t>(1, slotWidth(resType));
            const uint8_t savedTop = regTop_;
            const uint8_t lhsReg = compileExpr(*expr.left);
            const uint8_t exSlot = static_cast<uint8_t>(lhsReg + innerW);
            const size_t useRhs = emitJump(OpCode::JmpIfTrue, exSlot, span.line);
            if (lhsReg != dst && innerW > 0) {
                if (resType == sema::kStringType) emit(encodeABC(OpCode::StrClone, dst, lhsReg), span.line);
                else emit(encodeABC(OpCode::MovN, dst, lhsReg, innerW), span.line);
            }
            const size_t skipRhs = emitJump(OpCode::Jmp, 0, span.line);
            patchJump(useRhs, chunk_->code.size());
            emit(encodeABC(OpCode::FreeObj, exSlot), span.line);
            emit(encodeABC(OpCode::LoadNull, exSlot), span.line);
            const uint8_t rhsReg = compileExpr(*expr.right, dst, resType);
            if (rhsReg != dst) {
                if (resType == sema::kStringType) emit(encodeABC(OpCode::StrClone, dst, rhsReg), span.line);
                else emit(encodeABC(OpCode::MovN, dst, rhsReg, innerW), span.line);
            }
            patchJump(skipRhs, chunk_->code.size());
            regTop_ = savedTop;
            return dst;
        }
        const sema::TypeID resType = (expectedType != sema::kErrorType) ? expectedType : exprType(*expr.right);
        const uint8_t w = std::max<uint8_t>(1, slotWidth(resType));
        const uint8_t lhsReg = compileExpr(*expr.left, dst);
        if (lhsReg != dst) emit(encodeABC(OpCode::MovN, dst, lhsReg, w), span.line);
        const size_t skipRhs = emitJump(OpCode::JmpIfTrue, dst, span.line);
        const uint8_t rhsReg = compileExpr(*expr.right, dst, resType);
        if (rhsReg != dst) {
            if (resType == sema::kStringType) emit(encodeABC(OpCode::StrClone, dst, rhsReg), span.line);
            else emit(encodeABC(OpCode::MovN, dst, rhsReg, w), span.line);
        }
        patchJump(skipRhs, chunk_->code.size());
        return dst;
    }

    if (expr.op == TokenKind::QuestionEq) {
        if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.left->node)) {
            if (LocalVar* existing = findLocal(ident->name)) {
                const LocalVar varCopy = *existing;
                const size_t skipAssign = emitJump(OpCode::JmpIfTrue, varCopy.reg, span.line);
                const uint8_t savedTop = regTop_;
                const uint8_t rhsReg = compileExpr(*expr.right, varCopy.reg, varCopy.type, varCopy.isOwnedHeap);
                if (rhsReg != varCopy.reg) {
                    emit(encodeABC(OpCode::MovN, varCopy.reg, rhsReg, varCopy.slots), span.line);
                }
                regTop_ = savedTop;
                patchJump(skipAssign, chunk_->code.size());
                return varCopy.reg;
            }
        }
        return dst;
    }

    if (expr.op == TokenKind::AndAnd || expr.op == TokenKind::OrOr) {
        const uint8_t lhsReg = compileExpr(*expr.left, dst, sema::kBoolType);
        if (lhsReg != dst) emit(encodeABC(OpCode::Mov, dst, lhsReg), span.line);
        const OpCode jmpOp = (expr.op == TokenKind::AndAnd) ? OpCode::JmpIfFalse : OpCode::JmpIfTrue;
        const size_t shortCircuit = emitJump(jmpOp, dst, span.line);
        const uint8_t rhsReg = compileExpr(*expr.right, dst, sema::kBoolType);
        if (rhsReg != dst) emit(encodeABC(OpCode::Mov, dst, rhsReg), span.line);
        patchJump(shortCircuit, chunk_->code.size());
        return dst;
    }

    if (expr.op == TokenKind::PlusEq || expr.op == TokenKind::MinusEq ||
        expr.op == TokenKind::StarEq || expr.op == TokenKind::SlashEq ||
        expr.op == TokenKind::PercentEq || expr.op == TokenKind::ShlEq ||
        expr.op == TokenKind::ShrEq) {
        if (auto rit = sema_->resolvedCalls.find(&exprNode); rit != sema_->resolvedCalls.end() && rit->second) {
            const sema::MethodSig* opSig = rit->second;
            auto fit = sigToFuncIdx_.find(opSig);
            const bool useVirtual = opSig->isEmbody || fit == sigToFuncIdx_.end() ||
                                    (!opSig->isClassManage && !opSig->overrideQualifier.has_value());
            if (opSig->params.size() == 1 && (useVirtual || fit != sigToFuncIdx_.end())) {
                const sema::TypeID lType = exprType(*expr.left);
                const uint8_t w = std::max<uint8_t>(1, slotWidth(lType));
                const uint8_t rW = std::max<uint8_t>(1, slotWidth(opSig->params[0].type));
                const uint8_t savedTop = regTop_;
                const uint8_t callBase = allocRegs(static_cast<uint8_t>(std::max<uint8_t>(w, static_cast<uint8_t>(1 + rW))));

                const uint8_t lReg = compileExpr(*expr.left);
                if (lReg != callBase) emit(encodeABC(OpCode::Mov, callBase, lReg), span.line);
                const uint8_t rReg = compileExpr(*expr.right, static_cast<uint8_t>(callBase + 1), opSig->params[0].type);
                if (rReg != static_cast<uint8_t>(callBase + 1)) {
                    emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(callBase + 1), rReg, rW), span.line);
                }
                if (useVirtual) {
                    const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(*opSig));
                    emit(encodeABx(OpCode::CallVirtual, callBase, vslot), span.line);
                } else {
                    emit(encodeABx(OpCode::Call, callBase, fit->second), span.line);
                }

                if (const auto* memExpr = std::get_if<frontend::MemberExpr>(&expr.left->node)) {
                    const sema::TypeID objType = exprType(*memExpr->object);
                    if (const FieldLayout* fl = findFieldLayout(objType, memExpr->member)) {
                        const uint8_t objReg = compileExpr(*memExpr->object);
                        emit(encodeABC(OpCode::SetField, objReg, callBase, fl->slotOffset), span.line);
                    }
                } else if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.left->node)) {
                    if (const LocalVar* lv = findLocal(ident->name)) {
                        if (lv->reg != callBase) emit(encodeABC(OpCode::MovN, lv->reg, callBase, w), span.line);
                    } else if (hasThisReg_ && currentClass_) {
                        if (const FieldLayout* fl = findFieldLayout(currentClass_->typeId, ident->name)) {
                            emit(encodeABC(OpCode::SetField, 0, callBase, static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_)), span.line);
                        }
                    }
                }
                if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, w), span.line);
                regTop_ = savedTop;
                return dst;
            }
        }
        auto compoundOp = [&](bool isFloat) noexcept {
            switch (expr.op) {
                case TokenKind::PlusEq:    return isFloat ? OpCode::AddF64 : OpCode::AddI64;
                case TokenKind::MinusEq:   return isFloat ? OpCode::SubF64 : OpCode::SubI64;
                case TokenKind::StarEq:    return isFloat ? OpCode::MulF64 : OpCode::MulI64;
                case TokenKind::SlashEq:   return isFloat ? OpCode::DivF64 : OpCode::DivI64;
                case TokenKind::PercentEq: return isFloat ? OpCode::ModF64 : OpCode::ModI64;
                case TokenKind::ShlEq:     return OpCode::ShlI64;
                case TokenKind::ShrEq:     return OpCode::ShrI64;
                default:                   return OpCode::AddI64;
            }
        };

        if (const auto* memExpr = std::get_if<frontend::MemberExpr>(&expr.left->node)) {
            const sema::TypeID objType = exprType(*memExpr->object);
            if (const FieldLayout* fl = findFieldLayout(objType, memExpr->member)) {
                const uint8_t savedTop = regTop_;
                const uint8_t objReg = compileExpr(*memExpr->object);
                const uint8_t cur = allocRegs(1);
                emit(encodeABC(OpCode::GetField, cur, objReg, fl->slotOffset), span.line);
                const uint8_t rReg = compileExpr(*expr.right, std::nullopt, fl->type);
                emit(encodeABC(compoundOp(sema_->types.isFloat(fl->type)), cur, cur, rReg), span.line);
                emit(encodeABC(OpCode::SetField, objReg, cur, fl->slotOffset), span.line);
                regTop_ = savedTop;
                return dst;
            }
        }

        const auto* ident = std::get_if<frontend::IdentExpr>(&expr.left->node);
        const LocalVar* foundVar = ident ? findLocal(ident->name) : nullptr;

        if (!foundVar && ident) {
            if (auto acit = activeLambdaCaptures_.find(ident->name); acit != activeLambdaCaptures_.end() && acit->second.isBoxedCell) {
                const uint8_t savedTop = regTop_;
                const uint8_t cellTmp = allocRegs(1);
                emit(encodeABC(OpCode::GetField, cellTmp, 0, acit->second.slotOffset), span.line);
                if (expr.op == TokenKind::PlusEq && acit->second.type == sema::kStringType) {
                    const uint8_t curStr = allocRegs(kStringSlots);
                    emitCellLoad(curStr, cellTmp, acit->second.type, span);
                    const sema::TypeID rType = exprType(*expr.right);
                    const uint8_t rReg = compileExpr(*expr.right);
                    uint8_t rStr = rReg;
                    bool rStrTemp = (rReg >= savedTop && rType == sema::kStringType);
                    if (rType != sema::kStringType) {
                        rStr = allocRegs(kStringSlots);
                        emitToString(rStr, rReg, rType, span.line);
                        rStrTemp = true;
                    }
                    const uint8_t tmp = allocRegs(kStringSlots);
                    emit(encodeABC(OpCode::StrConcat, tmp, curStr, rStr), span.line);
                    emitCellStore(cellTmp, acit->second.type, tmp, span);
                    emit(encodeABC(OpCode::StrFree, curStr), span.line);
                    emit(encodeABC(OpCode::StrFree, tmp), span.line);
                    if (rStrTemp) emit(encodeABC(OpCode::StrFree, rStr), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                const uint8_t cur = allocRegs(1);
                emitCellLoad(cur, cellTmp, acit->second.type, span);
                const uint8_t rReg = compileExpr(*expr.right, std::nullopt, acit->second.type);
                emit(encodeABC(compoundOp(sema_->types.isFloat(acit->second.type)), cur, cur, rReg), span.line);
                emitCellStore(cellTmp, acit->second.type, cur, span);
                if (dst != cur) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
                regTop_ = savedTop;
                return dst;
            }
        }
        if (!foundVar && ident && hasThisReg_ && currentClass_) {
            if (const FieldLayout* fl = findFieldLayout(currentClass_->typeId, ident->name)) {
                const uint8_t savedTop = regTop_;
                const uint8_t cur = allocRegs(1);
                emit(encodeABC(OpCode::GetField, cur, 0, static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_)), span.line);
                const uint8_t rReg = compileExpr(*expr.right, std::nullopt, fl->type);
                emit(encodeABC(compoundOp(sema_->types.isFloat(fl->type)), cur, cur, rReg), span.line);
                emit(encodeABC(OpCode::SetField, 0, cur, static_cast<uint8_t>(fl->slotOffset + thisFieldOffset_)), span.line);
                regTop_ = savedTop;
                return dst;
            }
        }

        if (!foundVar) {
            reportError("Compound assignment target must be a local variable or field", span);
            return dst;
        }
        const LocalVar var = *foundVar;

        const uint8_t savedTop = regTop_;
        if (var.isBoxedCell) {
            if (expr.op == TokenKind::PlusEq && var.type == sema::kStringType) {
                const uint8_t curStr = allocRegs(kStringSlots);
                emitCellLoad(curStr, var.reg, var.type, span);
                const sema::TypeID rType = exprType(*expr.right);
                const uint8_t rReg = compileExpr(*expr.right);
                uint8_t rStr = rReg;
                bool rStrTemp = (rReg >= savedTop && rType == sema::kStringType);
                if (rType != sema::kStringType) {
                    rStr = allocRegs(kStringSlots);
                    emitToString(rStr, rReg, rType, span.line);
                    rStrTemp = true;
                }
                const uint8_t tmp = allocRegs(kStringSlots);
                emit(encodeABC(OpCode::StrConcat, tmp, curStr, rStr), span.line);
                emitCellStore(var.reg, var.type, tmp, span);
                emit(encodeABC(OpCode::StrFree, curStr), span.line);
                emit(encodeABC(OpCode::StrFree, tmp), span.line);
                if (rStrTemp) emit(encodeABC(OpCode::StrFree, rStr), span.line);
                regTop_ = savedTop;
                return dst;
            }
            const uint8_t cur = allocRegs(1);
            emitCellLoad(cur, var.reg, var.type, span);
            const uint8_t rReg = compileExpr(*expr.right, std::nullopt, var.type);
            emit(encodeABC(compoundOp(sema_->types.isFloat(var.type)), cur, cur, rReg), span.line);
            emitCellStore(var.reg, var.type, cur, span);
            if (dst != cur) emit(encodeABC(OpCode::Mov, dst, cur), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (expr.op == TokenKind::PlusEq && var.type == sema::kStringType) {
            const sema::TypeID rType = exprType(*expr.right);
            const uint8_t rReg = compileExpr(*expr.right);
            uint8_t rStr = rReg;
            bool rStrTemp = (rReg >= savedTop && rType == sema::kStringType);
            if (rType != sema::kStringType) {
                rStr = allocRegs(kStringSlots);
                emitToString(rStr, rReg, rType, span.line);
                rStrTemp = true;
            }
            const uint8_t tmp = allocRegs(kStringSlots);
            emit(encodeABC(OpCode::StrConcat, tmp, var.reg, rStr), span.line);
            emit(encodeABC(OpCode::StrFree, var.reg), span.line);
            emit(encodeABC(OpCode::MovN, var.reg, tmp, kStringSlots), span.line);
            if (rStrTemp) emit(encodeABC(OpCode::StrFree, rStr), span.line);
            regTop_ = savedTop;
            return var.reg;
        }

        const uint8_t rReg = compileExpr(*expr.right, std::nullopt, var.type);
        emit(encodeABC(compoundOp(sema_->types.isFloat(var.type)), var.reg, var.reg, rReg), span.line);
        regTop_ = savedTop;
        return var.reg;
    }

    sema::TypeID lType = exprType(*expr.left);
    sema::TypeID rType = exprType(*expr.right);

    if (expr.op == TokenKind::Plus && (lType == sema::kStringType || rType == sema::kStringType)) {
        const uint8_t savedTop = regTop_;
        const uint8_t lReg = compileExpr(*expr.left);
        const uint8_t rReg = compileExpr(*expr.right);

        uint8_t lStr = lReg;
        bool freeL = (lType == sema::kStringType && lReg >= savedTop);
        if (lType != sema::kStringType) {
            lStr = allocRegs(kStringSlots);
            emitToString(lStr, lReg, lType, span.line);
            freeL = true;
        }

        uint8_t rStr = rReg;
        bool freeR = (rType == sema::kStringType && rReg >= savedTop);
        if (rType != sema::kStringType) {
            rStr = allocRegs(kStringSlots);
            emitToString(rStr, rReg, rType, span.line);
            freeR = true;
        }

        emit(encodeABC(OpCode::StrConcat, dst, lStr, rStr), span.line);
        if (freeL) emit(encodeABC(OpCode::StrFree, lStr), span.line);
        if (freeR) emit(encodeABC(OpCode::StrFree, rStr), span.line);
        regTop_ = savedTop;
        return dst;
    }

    if (auto cit = sema_->resolvedCalls.find(&exprNode); cit != sema_->resolvedCalls.end() && cit->second) {
        const sema::MethodSig& sig = *cit->second;
        auto fit = sigToFuncIdx_.find(&sig);
        const bool useVirtual = sig.isEmbody || fit == sigToFuncIdx_.end() ||
                                (!sig.isClassManage && !sig.overrideQualifier.has_value());
        if (sig.params.size() == 1 && (useVirtual || fit != sigToFuncIdx_.end())) {
            const uint8_t savedTop = regTop_;
            const uint8_t pW = std::max<uint8_t>(1, slotWidth(sig.params[0].type));
            const uint8_t rW = slotWidth(sig.returnType);
            const uint8_t callBase = allocRegs(std::max<uint8_t>(static_cast<uint8_t>(1 + pW), rW));
            const uint8_t lReg = compileExpr(*expr.left, callBase);
            if (lReg != callBase) emit(encodeABC(OpCode::Mov, callBase, lReg), span.line);
            const uint8_t rReg = compileExpr(*expr.right, static_cast<uint8_t>(callBase + 1), sig.params[0].type);
            if (rReg != static_cast<uint8_t>(callBase + 1)) {
                if (sig.params[0].type == sema::kStringType) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), rReg), span.line);
                else emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(callBase + 1), rReg, pW), span.line);
            }
            if (useVirtual) {
                const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(sig));
                emit(encodeABx(OpCode::CallVirtual, callBase, vslot), span.line);
            } else {
                emit(encodeABx(OpCode::Call, callBase, fit->second), span.line);
            }
            if (rW > 0 && dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, rW), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (sema_->types.get(lType).kind == sema::TypeKind::Exceptional) {
        lType = sema_->types.get(lType).inner;
    }
    if (sema_->types.get(rType).kind == sema::TypeKind::Exceptional) {
        rType = sema_->types.get(rType).inner;
    }

    sema::TypeID opType = sema_->types.commonNumericType(lType, rType);
    if (opType == sema::kUntypedIntType && sema_->types.isNumeric(expectedType)) opType = expectedType;
    if (opType == sema::kUntypedIntType)   opType = sema::kIntType;
    if (opType == sema::kUntypedFloatType) opType = sema::kDoubleType;

    const uint8_t savedTop = regTop_;
    const uint8_t lReg = compileExpr(*expr.left, std::nullopt, opType);
    const uint8_t rReg = compileExpr(*expr.right, std::nullopt, opType);

    if ((expr.op == TokenKind::EqEq || expr.op == TokenKind::BangEq) &&
        (lType == sema::kStringType || rType == sema::kStringType)) {
        emit(encodeABC(OpCode::StrEq, dst, lReg, rReg), span.line);
        if (expr.op == TokenKind::BangEq) emit(encodeABC(OpCode::NotBool, dst, dst), span.line);
        if (lReg >= savedTop) emit(encodeABC(OpCode::StrFree, lReg), span.line);
        if (rReg >= savedTop) emit(encodeABC(OpCode::StrFree, rReg), span.line);
        regTop_ = savedTop;
        return dst;
    }

    if ((expr.op == TokenKind::Less || expr.op == TokenKind::LessEq ||
         expr.op == TokenKind::Greater || expr.op == TokenKind::GreaterEq) &&
        lType == sema::kStringType && rType == sema::kStringType) {
        const uint8_t callBase = allocRegs(static_cast<uint8_t>(kStringSlots * 2));
        emit(encodeABC(OpCode::StrClone, callBase, lReg), span.line);
        emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + kStringSlots), rReg), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::StringCompare)), span.line);
        const uint8_t zeroReg = allocRegs(1);
        emitIntConst(zeroReg, 0, span.line);
        OpCode cmpOp = OpCode::CmpLtI64;
        if (expr.op == TokenKind::LessEq) cmpOp = OpCode::CmpLeI64;
        else if (expr.op == TokenKind::Greater) cmpOp = OpCode::CmpGtI64;
        else if (expr.op == TokenKind::GreaterEq) cmpOp = OpCode::CmpGeI64;
        emit(encodeABC(cmpOp, dst, callBase, zeroReg), span.line);
        if (lReg >= savedTop) emit(encodeABC(OpCode::StrFree, lReg), span.line);
        if (rReg >= savedTop) emit(encodeABC(OpCode::StrFree, rReg), span.line);
        regTop_ = savedTop;
        return dst;
    }

    const bool isFloat = sema_->types.isFloat(opType);
    OpCode op = OpCode::Nop;
    switch (expr.op) {
        case TokenKind::Plus:      op = isFloat ? OpCode::AddF64 : OpCode::AddI64; break;
        case TokenKind::Minus:     op = isFloat ? OpCode::SubF64 : OpCode::SubI64; break;
        case TokenKind::Star:      op = isFloat ? OpCode::MulF64 : OpCode::MulI64; break;
        case TokenKind::Slash:     op = isFloat ? OpCode::DivF64 : OpCode::DivI64; break;
        case TokenKind::Percent:   op = isFloat ? OpCode::ModF64 : OpCode::ModI64; break;
        case TokenKind::Power:     op = isFloat ? OpCode::PowF64 : OpCode::PowI64; break;
        case TokenKind::Amp:       op = OpCode::BandI64; break;
        case TokenKind::Pipe:      op = OpCode::BorI64;  break;
        case TokenKind::Shl:       op = OpCode::ShlI64;  break;
        case TokenKind::Shr:       op = OpCode::ShrI64;  break;
        case TokenKind::EqEq:      op = isFloat ? OpCode::CmpEqF64 : OpCode::CmpEqI64; break;
        case TokenKind::BangEq:    op = isFloat ? OpCode::CmpNeF64 : OpCode::CmpNeI64; break;
        case TokenKind::Less:      op = isFloat ? OpCode::CmpLtF64 : OpCode::CmpLtI64; break;
        case TokenKind::LessEq:    op = isFloat ? OpCode::CmpLeF64 : OpCode::CmpLeI64; break;
        case TokenKind::Greater:   op = isFloat ? OpCode::CmpGtF64 : OpCode::CmpGtI64; break;
        case TokenKind::GreaterEq: op = isFloat ? OpCode::CmpGeF64 : OpCode::CmpGeI64; break;
        default: break;
    }

    emit(encodeABC(op, dst, lReg, rReg), span.line);
    if (!isFloat && (op == OpCode::AddI64 || op == OpCode::SubI64 || op == OpCode::MulI64 ||
                     op == OpCode::DivI64 || op == OpCode::ModI64 || op == OpCode::PowI64 ||
                     op == OpCode::BandI64 || op == OpCode::BorI64 || op == OpCode::ShlI64 ||
                     op == OpCode::ShrI64)) {
        emitBitIntNormalize(dst, opType, span.line);
    }
    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileNew(sema::TypeID clsType,
                             std::string_view typeName,
                             const std::vector<frontend::CallArg>* args,
                             const sema::MethodSig* ctorSig,
                             uint8_t dst,
                             bool allocOwned,
                             core::Span span) {
    const sema::TypeInfo& clsInfo = sema_->types.get(clsType);
    if (clsInfo.kind == sema::TypeKind::Incoming) {
        const sema::TypeID inner = clsInfo.inner;
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(2);
        emitIntConst(callBase, concurrencyElemKind(inner), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 1), (inner == sema::kNoneType) ? 0 : std::max<uint8_t>(1, slotWidth(inner)), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingNew)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (clsInfo.kind == sema::TypeKind::Channel) {
        const sema::TypeID inner = clsInfo.inner;
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(2);
        emitIntConst(callBase, concurrencyElemKind(inner), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 1), std::max<uint8_t>(1, slotWidth(inner)), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ChannelNew)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (clsInfo.kind == sema::TypeKind::Shared) {
        const sema::TypeID inner = clsInfo.inner;
        const uint8_t elemW = std::max<uint8_t>(1, slotWidth(inner));
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + elemW));
        emitIntConst(callBase, concurrencyElemKind(inner), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 1), elemW, span.line);
        if (args && !args->empty()) {
            const uint8_t valReg = static_cast<uint8_t>(callBase + 2);
            const uint8_t r = compileExpr(*(*args)[0].value, valReg, inner, isHeapRefType(inner));
            if (r != valReg) {
                if (inner == sema::kStringType) emit(encodeABC(OpCode::StrClone, valReg, r), span.line);
                else emit(encodeABC(OpCode::MovN, valReg, r, elemW), span.line);
            }
            if (const auto* id = std::get_if<frontend::IdentExpr>(&(*args)[0].value->node)) {
                if (LocalVar* lv = findLocal(id->name); lv && lv->isOwnedHeap) {
                    emit(encodeABC(OpCode::LoadNull, lv->reg), span.line);
                }
            }
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::SharedNew)), span.line);
        if (inner == sema::kStringType) {
            emit(encodeABC(OpCode::StrFree, static_cast<uint8_t>(callBase + 2)), span.line);
        }
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }

    if (clsInfo.kind == sema::TypeKind::RawPointer) {
        auto rawElemBytes = [](sema::TypeID tid) noexcept -> int64_t {
            if (tid == sema::kByteType || tid == sema::kUbyteType || tid == sema::kBoolType) return 1;
            if (tid == sema::kShortType || tid == sema::kUshortType) return 2;
            if (tid == sema::kIntType || tid == sema::kUintType || tid == sema::kFloatType) return 4;
            return 8;
        };
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(2);
        emitIntConst(callBase, rawElemBytes(clsInfo.inner), span.line);
        if (args && !args->empty()) {
            const uint8_t cntReg = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kLongType, false);
            if (cntReg != static_cast<uint8_t>(callBase + 1)) {
                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), cntReg), span.line);
            }
        } else {
            emitIntConst(static_cast<uint8_t>(callBase + 1), 1, span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::RawPtrAlloc)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }

    const ClassLayout* layout = findLayout(clsType);
    if (!layout) {
        reportError("Unknown class layout for 'new " + std::string(typeName) + "'", span);
        return dst;
    }

    const uint8_t savedTop = regTop_;
    uint8_t paramSlots = 1;
    if (ctorSig) {
        for (const auto& p : ctorSig->params) {
            paramSlots = static_cast<uint8_t>(paramSlots + slotWidth(p.type));
        }
    }

    const uint8_t callBase = allocRegs(paramSlots);
    const OpCode newOp = (arenaDepth_ > 0 && !allocOwned)
        ? OpCode::NewObjArena
        : (allocOwned ? OpCode::NewObjOwned : OpCode::NewObjSafe);
    emit(encodeABx(newOp, callBase, layout->classIdx), span.line);

    if (ctorSig) {
        auto fit = sigToFuncIdx_.find(ctorSig);
        if (fit != sigToFuncIdx_.end()) {
            std::vector<const frontend::Expr*> ordered(ctorSig->params.size(), nullptr);
            if (args) {
                for (size_t i = 0; i < args->size(); ++i) {
                    size_t pIdx = i;
                    if ((*args)[i].name) {
                        for (size_t p = 0; p < ctorSig->params.size(); ++p) {
                            if (ctorSig->params[p].name == *(*args)[i].name) { pIdx = p; break; }
                        }
                    }
                    if (pIdx < ordered.size() && !isDefaultPlaceholder(*(*args)[i].value)) {
                        ordered[pIdx] = (*args)[i].value.get();
                    }
                }
            }

            uint8_t cursor = static_cast<uint8_t>(callBase + 1);
            for (size_t p = 0; p < ctorSig->params.size(); ++p) {
                const frontend::Expr* argExpr = ordered[p]
                    ? ordered[p]
                    : (ctorSig->params[p].defaultValueExpr
                        ? ctorSig->params[p].defaultValueExpr
                        : (ctorSig->decl && p < ctorSig->decl->params.size() ? ctorSig->decl->params[p].defaultValue.get() : nullptr));
                const uint8_t w = slotWidth(ctorSig->params[p].type);
                if (argExpr) {
                    const uint8_t r = compileExpr(*argExpr, cursor, ctorSig->params[p].type, false);
                    if (r != cursor) {
                        if (ctorSig->params[p].type == sema::kStringType) {
                            emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                        } else {
                            emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
                        }
                    }
                }
                cursor = static_cast<uint8_t>(cursor + w);
            }
            emit(encodeABx(OpCode::Call, callBase, fit->second), span.line);
        }
    } else if (layout->defaultCtorFuncIdx) {
        emit(encodeABx(OpCode::Call, callBase, *layout->defaultCtorFuncIdx), span.line);
    }

    if (clsInfo.kind == sema::TypeKind::Mark && !ctorSig && args && !args->empty()) {
        if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType); clsSym && clsSym->decl) {
            const auto& fDecls = clsSym->decl->fields;
            for (size_t i = 0; i < args->size(); ++i) {
                const auto& a = (*args)[i];
                size_t fIdx = i;
                if (a.name) {
                    fIdx = fDecls.size();
                    for (size_t fi = 0; fi < fDecls.size(); ++fi) {
                        if (fDecls[fi].name == *a.name) { fIdx = fi; break; }
                    }
                }
                if (fIdx >= fDecls.size() || !a.value) continue;
                const std::string_view fname = fDecls[fIdx].name;
                auto flIt = layout->fields.find(fname);
                if (flIt == layout->fields.end()) continue;
                const FieldLayout& fl = flIt->second;
                const uint8_t w = std::max<uint8_t>(1, slotWidth(fl.type));
                const uint8_t fieldSavedTop = regTop_;
                const uint8_t tmpReg = allocRegs(w);
                const uint8_t r = compileExpr(*a.value, tmpReg, fl.type, false);
                if (fl.type == sema::kStringType) {
                    emit(encodeABC(OpCode::SetFieldStr, callBase, r, static_cast<uint8_t>(fl.slotOffset)), span.line);
                    if (r >= fieldSavedTop) emit(encodeABC(OpCode::StrFree, r), span.line);
                } else {
                    emit(encodeABC(OpCode::SetField, callBase, r, static_cast<uint8_t>(fl.slotOffset)), span.line);
                }
                regTop_ = fieldSavedTop;
            }
        }
    }

    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.io" && clsSym->decl->name == "File") {
        const uint8_t initReg = allocRegs(1 + kStringSlots);
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(initReg + 1), sema::kStringType);
            if (r != static_cast<uint8_t>(initReg + 1)) {
                emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(initReg + 1), r), span.line);
            }
        }
        emit(encodeABx(OpCode::HostCall, initReg, static_cast<uint16_t>(HostFuncId::FileNew)), span.line);
    }

    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.io" && clsSym->decl->name == "PrintWriter") {
        const uint8_t initReg = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(initReg + 1), sema::kStringType);
            if (r != static_cast<uint8_t>(initReg + 1)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(initReg + 1), r), span.line);
        }
        if (args && args->size() >= 2) {
            const uint8_t r = compileExpr(*(*args)[1].value, static_cast<uint8_t>(initReg + 1 + kStringSlots), sema::kBoolType);
            if (r != static_cast<uint8_t>(initReg + 1 + kStringSlots)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(initReg + 1 + kStringSlots), r), span.line);
        } else {
            emit(encodeABC(OpCode::LoadBool, static_cast<uint8_t>(initReg + 1 + kStringSlots), 0), span.line);
        }
        emit(encodeABx(OpCode::HostCall, initReg, static_cast<uint16_t>(HostFuncId::PrintWriterNew)), span.line);
    }

    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.io" && clsSym->decl->name == "Scanner") {
        const uint8_t initReg = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(initReg + 1), sema::kStringType);
            if (r != static_cast<uint8_t>(initReg + 1)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(initReg + 1), r), span.line);
        } else {
            const uint16_t kEmpty = module_.constants.addString("");
            emit(encodeABx(OpCode::LoadKStr, static_cast<uint8_t>(initReg + 1), kEmpty), span.line);
        }
        if (args && args->size() >= 2) {
            const uint8_t r = compileExpr(*(*args)[1].value, static_cast<uint8_t>(initReg + 1 + kStringSlots), sema::kBoolType);
            if (r != static_cast<uint8_t>(initReg + 1 + kStringSlots)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(initReg + 1 + kStringSlots), r), span.line);
        } else {
            emit(encodeABC(OpCode::LoadBool, static_cast<uint8_t>(initReg + 1 + kStringSlots), 0), span.line);
        }
        emit(encodeABx(OpCode::HostCall, initReg, static_cast<uint16_t>(HostFuncId::ScannerNew)), span.line);
    }

    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.core" && clsSym->decl->name == "MutexLock") {
        const uint8_t initReg = allocRegs(1);
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        emit(encodeABx(OpCode::HostCall, initReg, static_cast<uint16_t>(HostFuncId::MutexNew)), span.line);
    }

    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.net.http" && clsSym->decl->name == "HttpClient") {
        const uint8_t initReg = allocRegs(2);
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(initReg + 1), sema::kIntType);
            if (r != static_cast<uint8_t>(initReg + 1)) {
                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(initReg + 1), r), span.line);
            }
        } else {
            emitIntConst(static_cast<uint8_t>(initReg + 1), 5000, span.line);
        }
        emit(encodeABx(OpCode::HostCall, initReg, static_cast<uint16_t>(HostFuncId::HttpClientNew)), span.line);
    }

    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.net.http" && clsSym->decl->name == "HttpServer") {
        const uint8_t initReg = allocRegs(2 + kStringSlots);
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(initReg + 1), sema::kIntType);
            if (r != static_cast<uint8_t>(initReg + 1)) {
                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(initReg + 1), r), span.line);
            }
        } else {
            emitIntConst(static_cast<uint8_t>(initReg + 1), 0, span.line);
        }
        if (args && args->size() >= 2) {
            const uint8_t r = compileExpr(*(*args)[1].value, static_cast<uint8_t>(initReg + 2), sema::kStringType);
            if (r != static_cast<uint8_t>(initReg + 2)) {
                emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(initReg + 2), r), span.line);
            }
        } else {
            const uint16_t kHost = module_.constants.addString("127.0.0.1");
            emit(encodeABx(OpCode::LoadKStr, static_cast<uint8_t>(initReg + 2), kHost), span.line);
        }
        emit(encodeABx(OpCode::HostCall, initReg, static_cast<uint16_t>(HostFuncId::HttpServerNew)), span.line);
    }

    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.core" &&
        (clsSym->decl->name == "AtomicInt" || clsSym->decl->name == "AtomicBool")) {
        const uint8_t initReg = allocRegs(2);
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        if (args && !args->empty()) {
            const sema::TypeID expectedT = (clsSym->decl->name == "AtomicInt") ? sema::kIntType : sema::kBoolType;
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(initReg + 1), expectedT);
            if (r != static_cast<uint8_t>(initReg + 1)) {
                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(initReg + 1), r), span.line);
            }
        } else {
            emitIntConst(static_cast<uint8_t>(initReg + 1), 0, span.line);
        }
        emit(encodeABx(OpCode::HostCall, initReg,
                       static_cast<uint16_t>(clsSym->decl->name == "AtomicInt"
                           ? HostFuncId::AtomicIntNew
                           : HostFuncId::AtomicBoolNew)),
             span.line);
    }
    if (const sema::ClassSymbol* clsSym = sema_->findClassByType(clsType);
        clsSym && clsSym->namespaceName == "kinet.core" && clsSym->decl && clsSym->decl->name == "ThreadPool") {
        const uint8_t initReg = allocRegs(2);
        emit(encodeABC(OpCode::Mov, initReg, callBase), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(initReg + 1), sema::kIntType);
            if (r != static_cast<uint8_t>(initReg + 1)) {
                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(initReg + 1), r), span.line);
            }
        } else {
            emitIntConst(static_cast<uint8_t>(initReg + 1), 4, span.line);
        }
        emit(encodeABx(OpCode::HostCall, initReg, static_cast<uint16_t>(HostFuncId::ThreadPoolNew)), span.line);
    }

    if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileArrayLiteral(const frontend::ArrayLiteralExpr& expr,
                                      uint8_t dst,
                                      sema::TypeID arrType,
                                      bool allocOwned,
                                      core::Span span) {
    const sema::TypeInfo& info = sema_->types.get(arrType);
    const sema::TypeID elemType = (info.kind == sema::TypeKind::Array) ? info.inner : sema::kIntType;
    const uint8_t elemSlots = std::max<uint8_t>(1, slotWidth(elemType));
    const bool isRefElem = isHeapRefType(elemType);
    const bool useArena = (arenaDepth_ > 0 && !allocOwned);
    const uint8_t flags = static_cast<uint8_t>(
        (elemSlots & kArrSlotsMask) |
        (elemType == sema::kStringType ? kArrFlagString : 0u) |
        (isRefElem ? kArrFlagRef : 0u) |
        (useArena ? kArrFlagArena : (allocOwned ? kArrFlagOwned : 0u)));

    const uint8_t savedTop = regTop_;
    const uint8_t lenReg = allocRegs(1);
    emitIntConst(lenReg, static_cast<int64_t>(expr.elements.size()), span.line);
    emit(encodeABC(OpCode::NewArr, dst, lenReg, flags), span.line);

    const uint8_t idxReg = allocRegs(1);
    for (size_t i = 0; i < expr.elements.size(); ++i) {
        const uint8_t elemSaved = regTop_;
        emitIntConst(idxReg, static_cast<int64_t>(i), span.line);
        const uint8_t valReg = compileExpr(*expr.elements[i], std::nullopt, elemType, false);
        emit(encodeABC(OpCode::ArrSet, dst, idxReg, valReg), span.line);
        if (elemType == sema::kStringType && valReg >= elemSaved) {
            emit(encodeABC(OpCode::StrFree, valReg), span.line);
        }
        regTop_ = elemSaved;
    }

    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileTupleExpr(const frontend::TupleExpr& expr,
                                     uint8_t dst,
                                     sema::TypeID expectedType,
                                     core::Span span) {
    (void)span;
    sema::TypeID tupType = expectedType;
    if (tupType != sema::kErrorType) {
        const auto& ti = sema_->types.get(tupType);
        if ((ti.kind == sema::TypeKind::Nullable || ti.kind == sema::TypeKind::NonNull) &&
            sema_->types.get(ti.inner).kind == sema::TypeKind::Tuple) {
            tupType = ti.inner;
        }
    }
    const auto& tInfo = sema_->types.get(tupType);
    const bool hasTupExp = (tInfo.kind == sema::TypeKind::Tuple && tInfo.elements.size() == expr.elements.size());

    uint8_t off = 0;
    for (size_t i = 0; i < expr.elements.size(); ++i) {
        const sema::TypeID rawEl = exprType(*expr.elements[i]);
        const sema::TypeID matEl = (rawEl == sema::kUntypedIntType) ? sema::kIntType
            : ((rawEl == sema::kUntypedFloatType) ? sema::kDoubleType : rawEl);
        const sema::TypeID elType = hasTupExp ? tInfo.elements[i] : matEl;
        const uint8_t elDst = static_cast<uint8_t>(dst + off);
        const bool needBox = (sema_->types.get(elType).kind == sema::TypeKind::Union &&
                              sema_->types.get(matEl).kind != sema::TypeKind::Union) ||
                             (sema_->types.get(elType).kind == sema::TypeKind::Exceptional &&
                              sema_->types.get(matEl).kind != sema::TypeKind::Exceptional);
        const uint8_t savedElTop = regTop_;
        const uint8_t r = compileExpr(*expr.elements[i], needBox ? std::nullopt : std::optional<uint8_t>(elDst), elType);
        if (needBox) {
            emitBoxValueIfNeeded(elDst, elType, r, matEl, span.line);
        } else if (r != elDst) {
            if (elType == sema::kStringType) emit(encodeABC(OpCode::StrClone, elDst, r), span.line);
            else emit(encodeABC(OpCode::MovN, elDst, r, std::max<uint8_t>(1, slotWidth(elType))), span.line);
        }
        regTop_ = savedElTop;
        off = static_cast<uint8_t>(off + slotWidth(elType));
    }
    return dst;
}

uint8_t Compiler::compileCall(const frontend::CallExpr& expr,
                              uint8_t dst,
                              sema::TypeID callResultType,
                              bool allocOwned,
                              core::Span span) {
    if (auto eit = sema_->resolvedExternCalls.find(expr.callee.get()); eit != sema_->resolvedExternCalls.end() && eit->second) {
        const auto& ext = *eit->second;
        const uint16_t extIdx = registerExternFunc(ext.name, ext.libPath, ext.returnType, ext.paramTypes);
        return compileExternCall(extIdx, ext.returnType, ext.paramTypes, &expr.args, dst, span);
    }

    const sema::MethodSig* sig = nullptr;
    if (auto it = sema_->resolvedCalls.find(expr.callee.get()); it != sema_->resolvedCalls.end()) {
        sig = it->second;
    }

    if (const auto* nw = std::get_if<frontend::NewExpr>(&expr.callee->node)) {
        return compileNew(callResultType, nw->type.name, &expr.args, sig, dst, allocOwned, span);
    }

    {
        const frontend::Expr* ct = expr.callee.get();
        if (const auto* fun = std::get_if<frontend::FunExpr>(&ct->node)) ct = fun->target.get();
        if (const auto* uni = std::get_if<frontend::UnifierExpr>(&ct->node)) ct = uni->target.get();
        if (const auto* mem = std::get_if<frontend::MemberExpr>(&ct->node)) {
            if (const auto* objId = std::get_if<frontend::IdentExpr>(&mem->object->node);
                objId && mem->member == "fromBytes") {
                if (auto pTid = sema_->types.lookupByName(objId->name)) {
                    if (const sema::ClassSymbol* pCls = sema_->findClassByType(*pTid); pCls && pCls->isPacked) {
                        if (const ClassLayout* pLay = findLayout(pCls->typeId)) {
                            const uint8_t savedTop = regTop_;
                            const uint8_t callBase = allocRegs(3);
                            emitIntConst(callBase, static_cast<int64_t>(pLay->classIdx), span.line);
                            if (!expr.args.empty()) {
                                const sema::TypeID ubyteArrT = exprType(*expr.args[0].value);
                                const uint8_t r = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + 1), ubyteArrT);
                                if (r != static_cast<uint8_t>(callBase + 1)) {
                                    emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
                                }
                            } else {
                                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 1)), span.line);
                            }
                            emitIntConst(static_cast<uint8_t>(callBase + 2), allocOwned ? 1 : 0, span.line);
                            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::PackedFromBytes)), span.line);
                            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                            regTop_ = savedTop;
                            return dst;
                        }
                    }
                }
            }
            if (const auto* objId = std::get_if<frontend::IdentExpr>(&mem->object->node); objId && objId->name == "Incoming") {
                const std::string_view sm = mem->member;
                if (sm == "completed" || sm == "failed" || sm == "supplyAsync" || sm == "runAsync" || sm == "allOf" || sm == "anyOf") {
                    const uint8_t savedTop = regTop_;
                    const sema::TypeInfo& resInfo = sema_->types.get(callResultType);
                    const sema::TypeID outInner = (resInfo.kind == sema::TypeKind::Incoming) ? resInfo.inner : sema::kAnyType;
                    const uint8_t outKind = concurrencyElemKind(outInner);
                    const uint8_t outSlots = (outInner == sema::kNoneType) ? 0 : std::max<uint8_t>(1, slotWidth(outInner));
                    if (sm == "completed") {
                        const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + std::max<uint8_t>(1, outSlots)));
                        emitIntConst(callBase, outKind, span.line);
                        emitIntConst(static_cast<uint8_t>(callBase + 1), outSlots, span.line);
                        if (!expr.args.empty()) {
                            const uint8_t r = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + 2), outInner);
                            if (r != static_cast<uint8_t>(callBase + 2)) {
                                if (outInner == sema::kStringType) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
                                else emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(callBase + 2), r, std::max<uint8_t>(1, outSlots)), span.line);
                            }
                        }
                        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingCompleted)), span.line);
                        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                        regTop_ = savedTop;
                        return dst;
                    }
                    if (sm == "failed") {
                        const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
                        emitIntConst(callBase, outKind, span.line);
                        emitIntConst(static_cast<uint8_t>(callBase + 1), outSlots, span.line);
                        if (!expr.args.empty()) {
                            const uint8_t r = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                            if (r != static_cast<uint8_t>(callBase + 2)) {
                                emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
                            }
                        }
                        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingFailed)), span.line);
                        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                        regTop_ = savedTop;
                        return dst;
                    }
                    if (sm == "supplyAsync") {
                        const uint8_t callBase = allocRegs(5);
                        const sema::TypeID supType = !expr.args.empty() ? exprType(*expr.args[0].value) : sema::kErrorType;
                        if (!expr.args.empty()) {
                            const uint8_t r = compileExpr(*expr.args[0].value, callBase, supType, false);
                            if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
                        } else {
                            emit(encodeABC(OpCode::LoadNull, callBase), span.line);
                        }
                        const uint16_t getVslot = module_.getOrCreateVtableSlot("get^0#");
                        emitIntConst(static_cast<uint8_t>(callBase + 1), static_cast<int64_t>(getVslot), span.line);
                        if (expr.args.size() >= 2) {
                            const uint8_t pr = compileExpr(*expr.args[1].value, static_cast<uint8_t>(callBase + 2));
                            if (pr != static_cast<uint8_t>(callBase + 2)) {
                                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), pr), span.line);
                            }
                        } else {
                            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 2)), span.line);
                        }
                        emitIntConst(static_cast<uint8_t>(callBase + 3), outKind, span.line);
                        emitIntConst(static_cast<uint8_t>(callBase + 4), outSlots, span.line);
                        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingSupplyAsync)), span.line);
                        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                        regTop_ = savedTop;
                        return dst;
                    }
                    if (sm == "runAsync") {
                        const uint8_t callBase = allocRegs(4);
                        bool isInline = false;
                        if (!expr.args.empty()) {
                            isInline = std::holds_alternative<frontend::LambdaExpr>(expr.args[0].value->node);
                            const sema::TypeID actType = exprType(*expr.args[0].value);
                            const uint8_t r = compileExpr(*expr.args[0].value, callBase, actType, isInline);
                            if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
                        } else {
                            emit(encodeABC(OpCode::LoadNull, callBase), span.line);
                        }
                        const uint16_t runVslot = module_.getOrCreateVtableSlot("run^0#");
                        emitIntConst(static_cast<uint8_t>(callBase + 1), static_cast<int64_t>(runVslot), span.line);
                        if (expr.args.size() >= 2) {
                            const uint8_t pr = compileExpr(*expr.args[1].value, static_cast<uint8_t>(callBase + 2));
                            if (pr != static_cast<uint8_t>(callBase + 2)) {
                                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), pr), span.line);
                            }
                        } else {
                            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 2)), span.line);
                        }
                        emitIntConst(static_cast<uint8_t>(callBase + 3), isInline ? 1 : 0, span.line);
                        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingRunAsync)), span.line);
                        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                        regTop_ = savedTop;
                        return dst;
                    }
                    if (sm == "allOf") {
                        const size_t n = expr.args.size();
                        const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + n));
                        emitIntConst(callBase, static_cast<int64_t>(n), span.line);
                        for (size_t i = 0; i < n; ++i) {
                            const uint8_t r = compileExpr(*expr.args[i].value, static_cast<uint8_t>(callBase + 1 + i));
                            if (r != static_cast<uint8_t>(callBase + 1 + i)) {
                                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1 + i), r), span.line);
                            }
                        }
                        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingAllOf)), span.line);
                        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                        regTop_ = savedTop;
                        return dst;
                    }
                    if (sm == "anyOf") {
                        const size_t n = expr.args.size();
                        const uint8_t callBase = allocRegs(static_cast<uint8_t>(3 + n));
                        emitIntConst(callBase, outKind, span.line);
                        emitIntConst(static_cast<uint8_t>(callBase + 1), outSlots, span.line);
                        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(n), span.line);
                        for (size_t i = 0; i < n; ++i) {
                            const uint8_t r = compileExpr(*expr.args[i].value, static_cast<uint8_t>(callBase + 3 + i));
                            if (r != static_cast<uint8_t>(callBase + 3 + i)) {
                                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 3 + i), r), span.line);
                            }
                        }
                        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingAnyOf)), span.line);
                        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                        regTop_ = savedTop;
                        return dst;
                    }
                }
            }
            const sema::TypeID ot = exprType(*mem->object);
            const sema::TypeInfo& oInfo = sema_->types.get(ot);
            sema::TypeID actOt = (oInfo.kind == sema::TypeKind::Nullable && mem->isNullSafe) ? oInfo.inner : ot;
            actOt = sema_->types.unwrapExact(actOt);
            if (sema_->types.get(actOt).kind == sema::TypeKind::NonNull) {
                actOt = sema_->types.get(actOt).inner;
            }
            const sema::TypeInfo& aInfo = sema_->types.get(actOt);
            if (aInfo.kind == sema::TypeKind::Channel || aInfo.kind == sema::TypeKind::Shared ||
                aInfo.kind == sema::TypeKind::Incoming || aInfo.kind == sema::TypeKind::RawPointer) {
                return compileConcurrencyCall(actOt, mem->member, mem->object.get(), &expr.args, dst, span);
            }
            if (actOt == sema::kStringType) {
                const uint8_t savedTop = regTop_;
                const std::string_view fn = mem->member;
                if (fn == "charAt" || fn == "charCodeAt") {
                    const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots));
                    const uint8_t rStr = compileExpr(*mem->object, callBase, sema::kStringType, false);
                    if (rStr != callBase) emit(encodeABC(OpCode::StrClone, callBase, rStr), span.line);
                    if (!expr.args.empty()) {
                        const uint8_t rIdx = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kIntType);
                        if (rIdx != static_cast<uint8_t>(callBase + kStringSlots)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + kStringSlots), rIdx), span.line);
                    }
                    const HostFuncId hid = (fn == "charAt") ? HostFuncId::StringCharAt : HostFuncId::StringCharCodeAt;
                    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
                    const uint8_t rw = (fn == "charAt") ? kStringSlots : 1;
                    if (dst != callBase) {
                        if (rw > 1) emit(encodeABC(OpCode::MovN, dst, callBase, rw), span.line);
                        else emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                    }
                    regTop_ = savedTop;
                    return dst;
                }
                if (fn == "substring") {
                    const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
                    const uint8_t rStr = compileExpr(*mem->object, callBase, sema::kStringType, false);
                    if (rStr != callBase) emit(encodeABC(OpCode::StrClone, callBase, rStr), span.line);
                    if (expr.args.size() >= 1) {
                        const uint8_t r1 = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kIntType);
                        if (r1 != static_cast<uint8_t>(callBase + kStringSlots)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + kStringSlots), r1), span.line);
                    }
                    if (expr.args.size() >= 2) {
                        const uint8_t r2 = compileExpr(*expr.args[1].value, static_cast<uint8_t>(callBase + kStringSlots + 1), sema::kIntType);
                        if (r2 != static_cast<uint8_t>(callBase + kStringSlots + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + kStringSlots + 1), r2), span.line);
                    } else {
                        emitIntConst(static_cast<uint8_t>(callBase + kStringSlots + 1), -1, span.line);
                    }
                    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::StringSubstring)), span.line);
                    if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (fn == "indexOf" || fn == "lastIndexOf" || fn == "startsWith" || fn == "endsWith" ||
                    fn == "contains" || fn == "equalsIgnoreCase" || fn == "split") {
                    const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 * kStringSlots));
                    const uint8_t rStr = compileExpr(*mem->object, callBase, sema::kStringType, false);
                    if (rStr != callBase) emit(encodeABC(OpCode::StrClone, callBase, rStr), span.line);
                    if (!expr.args.empty()) {
                        const uint8_t rArg = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kStringType);
                        if (rArg != static_cast<uint8_t>(callBase + kStringSlots)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + kStringSlots), rArg), span.line);
                    }
                    HostFuncId hid = HostFuncId::StringIndexOf;
                    if (fn == "lastIndexOf")           hid = HostFuncId::StringLastIndexOf;
                    else if (fn == "startsWith")       hid = HostFuncId::StringStartsWith;
                    else if (fn == "endsWith")         hid = HostFuncId::StringEndsWith;
                    else if (fn == "contains")         hid = HostFuncId::StringContains;
                    else if (fn == "equalsIgnoreCase") hid = HostFuncId::StringEqualsIgnoreCase;
                    else if (fn == "split")            hid = HostFuncId::StringSplit;
                    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
                    if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (fn == "repeat") {
                    const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots));
                    const uint8_t rStr = compileExpr(*mem->object, callBase, sema::kStringType, false);
                    if (rStr != callBase) emit(encodeABC(OpCode::StrClone, callBase, rStr), span.line);
                    if (!expr.args.empty()) {
                        const uint8_t rCnt = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kIntType);
                        if (rCnt != static_cast<uint8_t>(callBase + kStringSlots)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + kStringSlots), rCnt), span.line);
                    }
                    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::StringRepeat)), span.line);
                    if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
                if (fn == "replace") {
                    const uint8_t callBase = allocRegs(static_cast<uint8_t>(3 * kStringSlots));
                    const uint8_t rStr = compileExpr(*mem->object, callBase, sema::kStringType, false);
                    if (rStr != callBase) emit(encodeABC(OpCode::StrClone, callBase, rStr), span.line);
                    if (expr.args.size() >= 1) {
                        const uint8_t r1 = compileExpr(*expr.args[0].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kStringType);
                        if (r1 != static_cast<uint8_t>(callBase + kStringSlots)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + kStringSlots), r1), span.line);
                    }
                    if (expr.args.size() >= 2) {
                        const uint8_t r2 = compileExpr(*expr.args[1].value, static_cast<uint8_t>(callBase + 2 * kStringSlots), sema::kStringType);
                        if (r2 != static_cast<uint8_t>(callBase + 2 * kStringSlots)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2 * kStringSlots), r2), span.line);
                    }
                    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::StringReplace)), span.line);
                    if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
                    regTop_ = savedTop;
                    return dst;
                }
            }
            if (!sig && mem->member == "equals" && expr.args.size() == 1) {
                const uint8_t savedTop = regTop_;
                const uint8_t lhsReg = compileExpr(*mem->object);
                const uint8_t rhsReg = compileExpr(*expr.args[0].value);
                sema::TypeID rhsAct = sema_->types.unwrapExact(exprType(*expr.args[0].value));
                if (sema_->types.get(rhsAct).kind == sema::TypeKind::NonNull) {
                    rhsAct = sema_->types.get(rhsAct).inner;
                }
                if (actOt == sema::kStringType && rhsAct == sema::kStringType) {
                    emit(encodeABC(OpCode::StrEq, dst, lhsReg, rhsReg), span.line);
                } else if (sema_->types.isFloat(actOt)) {
                    emit(encodeABC(OpCode::CmpEqF64, dst, lhsReg, rhsReg), span.line);
                } else {
                    emit(encodeABC(OpCode::CmpEqI64, dst, lhsReg, rhsReg), span.line);
                }
                regTop_ = savedTop;
                return dst;
            }
        }
    }

    if (!sig) {
        reportError("Unresolved method call during IR generation", span);
        return dst;
    }

    const bool packVararg = sema_->varargCallSites.contains(expr.callee.get());

    {
        std::optional<uint8_t> recvReg;
        const uint8_t savedRecv = regTop_;
        if (!sig->isClassManage) {
            const frontend::Expr* ct = expr.callee.get();
            if (const auto* fun = std::get_if<frontend::FunExpr>(&ct->node)) ct = fun->target.get();
            if (const auto* uni = std::get_if<frontend::UnifierExpr>(&ct->node)) ct = uni->target.get();
            if (const auto* mem = std::get_if<frontend::MemberExpr>(&ct->node)) {
                recvReg = compileExpr(*mem->object);
            } else if (outerThisCaptureSlot_) {
                const uint8_t otReg = allocRegs(1);
                emit(encodeABC(OpCode::GetField, otReg, 0, *outerThisCaptureSlot_), span.line);
                recvReg = otReg;
            } else if (hasThisReg_) {
                recvReg = 0;
            }
        }
        if (auto intr = tryCompileConcurrencyIntrinsic(*sig, recvReg, &expr.args, dst, span)) {
            regTop_ = savedRecv;
            return *intr;
        }
        regTop_ = savedRecv;
    }

    if (isHandleClass(sig->ownerClass)) {
        std::optional<uint8_t> recvReg;
        const uint8_t savedRecv = regTop_;
        if (!sig->isClassManage) {
            const frontend::Expr* ct = expr.callee.get();
            if (const auto* fun = std::get_if<frontend::FunExpr>(&ct->node)) ct = fun->target.get();
            if (const auto* uni = std::get_if<frontend::UnifierExpr>(&ct->node)) ct = uni->target.get();
            if (const auto* mem = std::get_if<frontend::MemberExpr>(&ct->node)) {
                recvReg = compileExpr(*mem->object);
            }
        }
        const uint8_t res = compileHostCall(*sig, recvReg, &expr.args, dst, span, packVararg, callResultType);
        regTop_ = savedRecv;
        return res;
    }

    if (sig->isExtern) {
        std::vector<sema::TypeID> pTypes;
        pTypes.reserve(sig->params.size());
        for (const auto& p : sig->params) pTypes.push_back(p.type);
        const uint16_t extIdx = registerExternFunc(sig->name, sig->externLib, sig->returnType, pTypes);
        return compileExternCall(extIdx, sig->returnType, pTypes, &expr.args, dst, span);
    }

    if (sig->ownerClass == "Console" && (sig->name == "log" || sig->name == "print") && !expr.args.empty()) {
        const uint8_t savedTop = regTop_;
        const uint8_t noNewline = (sig->name == "print") ? 1u : 0u;
        sema::TypeID aType = exprType(*expr.args[0].value);
        const uint8_t aReg = compileExpr(*expr.args[0].value);
        if (sema_->types.get(aType).kind == sema::TypeKind::Exceptional) {
            aType = sema_->types.get(aType).inner;
        }

        const sema::TypeID unwrapped = sema_->types.unwrapExact(aType);
        const auto aKind = sema_->types.get(unwrapped).kind;
        const bool useToString =
            (unwrapped == sema::kNullType) ||
            (aKind == sema::TypeKind::Intersection) ||
            (aKind == sema::TypeKind::Self) ||
            (aKind == sema::TypeKind::Nullable &&
             (sema_->types.get(unwrapped).inner == sema::kStringType ||
              isHeapRefType(sema_->types.get(unwrapped).inner))) ||
            (sema_->findClassByType(unwrapped) != nullptr);

        if (aType == sema::kStringType) {
            emit(encodeABC(OpCode::PrintStr, aReg, noNewline), span.line);
            if (aReg >= savedTop) emit(encodeABC(OpCode::StrFree, aReg), span.line);
        } else if (useToString) {
            const uint8_t strReg = allocRegs(kStringSlots);
            emitToString(strReg, aReg, aType, span.line);
            emit(encodeABC(OpCode::PrintStr, strReg, noNewline), span.line);
            emit(encodeABC(OpCode::StrFree, strReg), span.line);
        } else if (sema_->types.isFloat(aType)) {
            emit(encodeABC(OpCode::PrintF64, aReg, noNewline), span.line);
        } else if (aType == sema::kBoolType) {
            emit(encodeABC(OpCode::PrintBool, aReg, noNewline), span.line);
        } else {
            emit(encodeABC(OpCode::PrintI64, aReg, noNewline), span.line);
        }
        regTop_ = savedTop;
        return dst;
    }

    bool isMemberReceiver = false;
    {
        const frontend::Expr* ct = expr.callee.get();
        if (const auto* fun = std::get_if<frontend::FunExpr>(&ct->node)) ct = fun->target.get();
        if (const auto* uni = std::get_if<frontend::UnifierExpr>(&ct->node)) ct = uni->target.get();
        isMemberReceiver = std::holds_alternative<frontend::MemberExpr>(ct->node);
    }
    const bool useVirtual = isMemberReceiver &&
                            !sig->isClassManage &&
                            !(sig->decl && (sig->decl->isConstructor || sig->decl->isDestructor)) &&
                            !sig->overrideQualifier.has_value();

    std::optional<uint8_t> recvReg;
    const uint8_t savedRecv = regTop_;
    if (!sig->isClassManage) {
        const frontend::Expr* target = expr.callee.get();
        if (const auto* fun = std::get_if<frontend::FunExpr>(&target->node)) target = fun->target.get();
        if (const auto* uni = std::get_if<frontend::UnifierExpr>(&target->node)) target = uni->target.get();
        if (const auto* mem = std::get_if<frontend::MemberExpr>(&target->node)) {
            recvReg = compileExpr(*mem->object);
        } else if (outerThisCaptureSlot_) {
            const uint8_t otReg = allocRegs(1);
            emit(encodeABC(OpCode::GetField, otReg, 0, *outerThisCaptureSlot_), span.line);
            recvReg = otReg;
        } else if (hasThisReg_) {
            recvReg = 0;
        }
    }
    const uint8_t res = compileMethodCallWithRecv(*sig, recvReg, expr.args, expr.callee.get(), dst, span, useVirtual, packVararg);
    regTop_ = savedRecv;
    return res;
}

uint8_t Compiler::compileMethodCallWithRecv(const sema::MethodSig& sig,
                                            std::optional<uint8_t> receiverReg,
                                            const std::vector<frontend::CallArg>& args,
                                            const frontend::Expr* callSite,
                                            uint8_t dst,
                                            core::Span span,
                                            bool useVirtual,
                                            bool packVararg) {
    auto fit = sigToFuncIdx_.find(&sig);
    if (!useVirtual && fit == sigToFuncIdx_.end()) {
        reportError("Method '" + std::string(sig.name) + "' has no compiled body", span);
        return dst;
    }

    std::vector<const frontend::Expr*> ordered(sig.params.size(), nullptr);
    std::vector<std::string_view> providedLocalNames(sig.params.size());
    if (packVararg && !sig.params.empty()) {
        const size_t fixedCount = sig.params.size() - 1;
        for (size_t i = 0; i < fixedCount && i < args.size(); ++i) {
            if (!isDefaultPlaceholder(*args[i].value)) {
                ordered[i] = args[i].value.get();
            }
        }
    } else {
        size_t posCursor = 0;
        for (size_t i = 0; i < args.size(); ++i) {
            size_t pIdx = sig.params.size();
            if (args[i].name) {
                for (size_t p = 0; p < sig.params.size(); ++p) {
                    if (sig.params[p].name == *args[i].name) { pIdx = p; break; }
                }
            } else {
                while (posCursor < sig.params.size() && sig.params[posCursor].isProvided) ++posCursor;
                pIdx = posCursor++;
            }
            if (pIdx < ordered.size() && !isDefaultPlaceholder(*args[i].value)) {
                ordered[pIdx] = args[i].value.get();
            }
        }
    }
    if (callSite) {
        if (auto pbit = sema_->providedBindings.find(callSite); pbit != sema_->providedBindings.end()) {
            for (const auto& pb : pbit->second) {
                for (size_t p = 0; p < sig.params.size(); ++p) {
                    if (sig.params[p].isProvided && sig.params[p].name == pb.paramName) {
                        if (pb.provideExpr) ordered[p] = pb.provideExpr;
                        else providedLocalNames[p] = pb.localName;
                        break;
                    }
                }
            }
        }
    }

    const uint8_t savedTop = regTop_;
    const bool isExtMethod = (sig.extensionTargetTypeId != sema::kErrorType);
    const bool effectiveVirtual = useVirtual && !isExtMethod;
    const bool needsThis = !sig.isClassManage || isExtMethod;
    const uint8_t thisSlots = needsThis ? std::max<uint8_t>(1, slotWidth(isExtMethod ? sig.extensionTargetTypeId : sema::kAnyType)) : 0;
    const uint8_t retSlots = slotWidth(sig.returnType);
    uint8_t paramSlots = thisSlots;
    uint8_t numFrameParams = 0;
    for (const auto& p : sig.params) {
        paramSlots = static_cast<uint8_t>(paramSlots + slotWidth(p.type));
        if (const auto* fc = sema_->findClassByType(p.type); fc && fc->isFrame) {
            ++numFrameParams;
        }
    }

    const uint8_t keepBase = (numFrameParams > 0) ? allocRegs(numFrameParams) : 0;
    uint8_t nextKeepIdx = 0;
    const uint8_t asyncOffset = sig.isAsync ? 5u : 0u;
    const uint8_t callBase = allocRegs(std::max<uint8_t>(static_cast<uint8_t>(asyncOffset + paramSlots), retSlots));
    std::vector<std::pair<uint8_t, sema::TypeID>> tempFrameCopies;
    struct LinkWriteback { uint8_t paramReg; uint8_t localReg; uint8_t slots; };
    std::vector<LinkWriteback> linkWritebacks;
    uint8_t cursor = static_cast<uint8_t>(callBase + asyncOffset);

    if (sig.isAsync) {
        const sema::TypeID innerRet = sema_->types.get(sig.returnType).inner;
        const uint16_t targetFnOrSlot = useVirtual ? module_.getOrCreateVtableSlot(vtableKey(sig)) : fit->second;
        emitIntConst(callBase, static_cast<int64_t>(targetFnOrSlot), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 1), useVirtual ? 1 : 0, span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 2), concurrencyElemKind(innerRet), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 3), slotWidth(innerRet), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 4), paramSlots, span.line);
    }

    if (needsThis) {
        if (receiverReg) {
            if (*receiverReg != cursor) {
                if (isExtMethod && sig.extensionTargetTypeId == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, cursor, *receiverReg), span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, cursor, *receiverReg, thisSlots), span.line);
                }
            }
        } else {
            emit(encodeABC(OpCode::LoadNull, cursor), span.line);
        }
        cursor = static_cast<uint8_t>(cursor + thisSlots);
    }

    for (size_t p = 0; p < sig.params.size(); ++p) {
        if (packVararg && p + 1 == sig.params.size()) {
            const size_t fixedCount = sig.params.size() - 1;
            const size_t varCount = (args.size() > fixedCount) ? (args.size() - fixedCount) : 0;
            const sema::TypeID elemType = sema_->types.get(sig.params[p].type).inner;
            const uint8_t elemSlots = std::max<uint8_t>(1, slotWidth(elemType));
            const bool isRefElem = isHeapRefType(elemType);
            const uint8_t flags = static_cast<uint8_t>(
                (elemSlots & kArrSlotsMask) |
                (elemType == sema::kStringType ? kArrFlagString : 0u) |
                (isRefElem ? kArrFlagRef : 0u));
            const uint8_t arrSaved = regTop_;
            const uint8_t lenReg = allocRegs(1);
            emitIntConst(lenReg, static_cast<int64_t>(varCount), span.line);
            emit(encodeABC(OpCode::NewArr, cursor, lenReg, flags), span.line);
            const uint8_t idxReg = allocRegs(1);
            for (size_t vi = 0; vi < varCount; ++vi) {
                const uint8_t elemSaved = regTop_;
                emitIntConst(idxReg, static_cast<int64_t>(vi), span.line);
                const uint8_t valReg = compileExpr(*args[fixedCount + vi].value, std::nullopt, elemType, false);
                emit(encodeABC(OpCode::ArrSet, cursor, idxReg, valReg), span.line);
                if (elemType == sema::kStringType && valReg >= elemSaved) {
                    emit(encodeABC(OpCode::StrFree, valReg), span.line);
                }
                regTop_ = elemSaved;
            }
            regTop_ = arrSaved;
            cursor = static_cast<uint8_t>(cursor + 1);
            continue;
        }
        const frontend::Expr* argExpr = ordered[p]
            ? ordered[p]
            : (sig.params[p].defaultValueExpr
                ? sig.params[p].defaultValueExpr
                : (sig.decl && p < sig.decl->params.size() ? sig.decl->params[p].defaultValue.get() : nullptr));
        const uint8_t w = slotWidth(sig.params[p].type);
        const bool argOwned = (sig.params[p].mode == sema::ParamMode::MoveScoped);
        const sema::ClassSymbol* pFrameCls = sema_->findClassByType(sig.params[p].type);
        const bool isFrameParam = pFrameCls && pFrameCls->isFrame;
        if (argExpr) {
            const sema::TypeID argT = exprType(*argExpr);
            const bool needArgBox =
                (sema_->types.get(sig.params[p].type).kind == sema::TypeKind::Union &&
                 sema_->types.get(argT).kind != sema::TypeKind::Union) ||
                (sema_->types.get(sig.params[p].type).kind == sema::TypeKind::Exceptional &&
                 sema_->types.get(argT).kind != sema::TypeKind::Exceptional) ||
                needsPrimitiveBoxing(sig.params[p].type, argT);
            const uint8_t r = compileExpr(*argExpr, needArgBox ? std::nullopt : std::optional<uint8_t>(cursor), sig.params[p].type, argOwned);
            if (needArgBox) {
                emitBoxValueIfNeeded(cursor, sig.params[p].type, r, argT, span.line);
            } else if (r != cursor) {
                if (isFrameParam && !argOwned && !sig.isAsync &&
                    (std::holds_alternative<frontend::IdentExpr>(argExpr->node) ||
                     std::holds_alternative<frontend::MemberExpr>(argExpr->node) ||
                     std::holds_alternative<frontend::IndexExpr>(argExpr->node))) {
                    const bool cloneOwned = (arenaDepth_ == 0) && currentMethod_ && currentMethod_->isNoGc;
                    emitFrameClone(cursor, r, sig.params[p].type, cloneOwned, span.line);
                    if (cloneOwned) {
                        const uint8_t keepReg = static_cast<uint8_t>(keepBase + nextKeepIdx++);
                        emit(encodeABC(OpCode::Mov, keepReg, cursor), span.line);
                        tempFrameCopies.emplace_back(keepReg, sig.params[p].type);
                    }
                } else if (sig.params[p].type == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
                }
            }
            if (argOwned && !isFrameParam) {
                if (const auto* argId = std::get_if<frontend::IdentExpr>(&argExpr->node)) {
                    if (LocalVar* srcLv = findLocal(argId->name); srcLv && srcLv->isOwnedHeap) {
                        emit(encodeABC(OpCode::LoadNull, srcLv->reg), span.line);
                    }
                }
            }
            if (sig.params[p].mode == sema::ParamMode::BorrowLink &&
                sema_->types.isValueType(sig.params[p].type) && !sig.isAsync) {
                if (const auto* argId = std::get_if<frontend::IdentExpr>(&argExpr->node)) {
                    if (LocalVar* srcLv = findLocal(argId->name)) {
                        linkWritebacks.push_back(LinkWriteback{cursor, srcLv->reg, w});
                    }
                }
            }
        } else if (!providedLocalNames[p].empty()) {
            if (LocalVar* lv = findLocal(providedLocalNames[p])) {
                if (sig.params[p].type == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, cursor, lv->reg), span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, cursor, lv->reg, w), span.line);
                }
            }
        }
        cursor = static_cast<uint8_t>(cursor + w);
    }

    if (sig.isAsync) {
        const frontend::Expr* execExpr = nullptr;
        for (const auto* mk : sig.appliedMarkAsts) {
            if (mk && mk->name == "async-thread" && !mk->args.empty() && mk->args[0].value) {
                execExpr = mk->args[0].value.get();
                break;
            }
        }
        if (execExpr) {
            const uint8_t execReg = compileExpr(*execExpr);
            const uint8_t totalArgs = static_cast<uint8_t>(5 + paramSlots);
            const uint8_t poolBase = allocRegs(static_cast<uint8_t>(1 + totalArgs));
            emit(encodeABC(OpCode::Mov, poolBase, execReg), span.line);
            emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(poolBase + 1), callBase, totalArgs), span.line);
            emit(encodeABx(OpCode::HostCall, poolBase, static_cast<uint16_t>(HostFuncId::AsyncSpawnOnPool)), span.line);
            if (dst != poolBase) emit(encodeABC(OpCode::Mov, dst, poolBase), span.line);
        } else {
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::AsyncSpawn)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        }
        regTop_ = savedTop;
        return dst;
    }

    if (effectiveVirtual) {
        const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(sig));
        emit(encodeABx(OpCode::CallVirtual, callBase, vslot), span.line);
    } else {
        emit(encodeABx(OpCode::Call, callBase, fit->second), span.line);
    }

    if (retSlots > 0 && dst != callBase) {
        emit(encodeABC(OpCode::MovN, dst, callBase, retSlots), span.line);
    }

    for (const auto& wb : linkWritebacks) {
        if (wb.paramReg >= callBase + retSlots) {
            emit(encodeABC(OpCode::MovN, wb.localReg, wb.paramReg, wb.slots), span.line);
        }
    }

    for (const auto& [tmpReg, tmpType] : tempFrameCopies) {
        emitDestroyAndFree(tmpReg, tmpType, span.line);
    }

    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileCascade(const frontend::Expr& exprNode,
                                 const frontend::CascadeExpr& expr,
                                 uint8_t dst,
                                 sema::TypeID targetType,
                                 bool allocOwned,
                                 core::Span span) {
    const sema::TypeID recvType = expr.isChain ? exprType(*expr.target) : targetType;
    const uint8_t objSavedTop = regTop_;
    uint8_t recvReg = dst;
    if (expr.isChain) {
        recvReg = compileExpr(*expr.target, std::nullopt, recvType, allocOwned);
    } else {
        const uint8_t objReg = compileExpr(*expr.target, dst, targetType, allocOwned);
        const uint8_t targetW = std::max<uint8_t>(1, slotWidth(targetType));
        if (objReg != dst) {
            emit(encodeABC(OpCode::MovN, dst, objReg, targetW), span.line);
        }
        recvReg = dst;
    }

    const sema::TypeID baseType = sema_->types.unwrapExact(recvType);

    if (expr.assignOp.has_value()) {
        const FieldLayout* fl = findFieldLayout(baseType, expr.member);
        if (!fl) {
            reportError("Unresolved field '" + std::string(expr.member) + "' in cascade", span);
            return dst;
        }
        const uint8_t savedTop = regTop_;
        const auto* fCls = sema_->findClassByType(fl->type);
        const bool fieldOwned =
            (fl->decl && (fl->decl->memoryColor == frontend::TokenKind::KwScoped ||
                          fl->decl->memoryColor == frontend::TokenKind::KwManual)) ||
            (fCls && (fCls->classMemoryColor == sema::MemoryColor::Scoped ||
                      fCls->classMemoryColor == sema::MemoryColor::Manual));
        const bool isScopedField = (fl->decl && fl->decl->memoryColor == frontend::TokenKind::KwScoped) ||
                                   (fCls && fCls->classMemoryColor == sema::MemoryColor::Scoped);

        auto storeField = [&](uint8_t valReg) {
            if (fl->bitFieldIdx >= 0) {
                emit(encodeABC(OpCode::SetBits, dst, valReg, static_cast<uint8_t>(fl->bitFieldIdx)), span.line);
            } else if (fl->type == sema::kStringType) {
                emit(encodeABC(OpCode::SetFieldStr, dst, valReg, fl->slotOffset), span.line);
            } else {
                if (isScopedField && isHeapRefType(fl->type)) {
                    const uint8_t oldReg = allocRegs(1);
                    emit(encodeABC(OpCode::GetField, oldReg, dst, fl->slotOffset), span.line);
                    emitDestroyAndFree(oldReg, fl->type, span.line);
                }
                emit(encodeABC(OpCode::SetField, dst, valReg, fl->slotOffset), span.line);
            }
        };

        if (*expr.assignOp == frontend::TokenKind::Assign) {
            const uint8_t valReg = compileExpr(*expr.assignRhs, std::nullopt, fl->type, fieldOwned);
            storeField(valReg);
            if (fl->type == sema::kStringType && valReg >= savedTop) {
                emit(encodeABC(OpCode::StrFree, valReg), span.line);
            }
        } else if (*expr.assignOp == frontend::TokenKind::QuestionEq) {
            const uint8_t curReg = allocRegs(std::max<uint8_t>(1, fl->slots));
            emit(encodeABC(fl->type == sema::kStringType ? OpCode::GetFieldStr : OpCode::GetField,
                           curReg, dst, fl->slotOffset), span.line);
            const size_t skipJmp = emitJump(OpCode::JmpIfTrue, curReg, span.line);
            const uint8_t valReg = compileExpr(*expr.assignRhs, std::nullopt, fl->type, fieldOwned);
            storeField(valReg);
            if (fl->type == sema::kStringType && valReg >= savedTop) {
                emit(encodeABC(OpCode::StrFree, valReg), span.line);
            }
            patchJump(skipJmp, chunk_->code.size());
        } else {
            const uint8_t curReg = allocRegs(std::max<uint8_t>(1, fl->slots));
            if (fl->bitFieldIdx >= 0) {
                emit(encodeABC(OpCode::GetBits, curReg, dst, static_cast<uint8_t>(fl->bitFieldIdx)), span.line);
            } else {
                emit(encodeABC(fl->type == sema::kStringType ? OpCode::GetFieldStr : OpCode::GetField,
                               curReg, dst, fl->slotOffset), span.line);
            }
            const sema::TypeID rhsType = exprType(*expr.assignRhs);
            const uint8_t rhsReg = compileExpr(*expr.assignRhs, std::nullopt, fl->type);
            const uint8_t resReg = allocRegs(std::max<uint8_t>(1, fl->slots));
            if (*expr.assignOp == frontend::TokenKind::PlusEq && fl->type == sema::kStringType) {
                uint8_t strRhs = rhsReg;
                if (rhsType != sema::kStringType) {
                    strRhs = allocRegs(kStringSlots);
                    emitToString(strRhs, rhsReg, rhsType, span.line);
                }
                emit(encodeABC(OpCode::StrConcat, resReg, curReg, strRhs), span.line);
                storeField(resReg);
                emit(encodeABC(OpCode::StrFree, curReg), span.line);
                emit(encodeABC(OpCode::StrFree, resReg), span.line);
                if (rhsType != sema::kStringType) emit(encodeABC(OpCode::StrFree, strRhs), span.line);
                else if (rhsReg >= savedTop) emit(encodeABC(OpCode::StrFree, rhsReg), span.line);
            } else {
                const bool isF = sema_->types.isFloat(fl->type);
                OpCode op = OpCode::AddI64;
                switch (*expr.assignOp) {
                    case frontend::TokenKind::PlusEq:    op = isF ? OpCode::AddF64 : OpCode::AddI64; break;
                    case frontend::TokenKind::MinusEq:   op = isF ? OpCode::SubF64 : OpCode::SubI64; break;
                    case frontend::TokenKind::StarEq:    op = isF ? OpCode::MulF64 : OpCode::MulI64; break;
                    case frontend::TokenKind::SlashEq:   op = isF ? OpCode::DivF64 : OpCode::DivI64; break;
                    case frontend::TokenKind::PercentEq: op = isF ? OpCode::ModF64 : OpCode::ModI64; break;
                    case frontend::TokenKind::ShlEq:     op = OpCode::ShlI64; break;
                    case frontend::TokenKind::ShrEq:     op = OpCode::ShrI64; break;
                    default: break;
                }
                emit(encodeABC(op, resReg, curReg, rhsReg), span.line);
                storeField(resReg);
            }
        }
        regTop_ = savedTop;
        return dst;
    }

    const sema::MethodSig* sig = nullptr;
    if (auto it = sema_->resolvedCalls.find(&exprNode); it != sema_->resolvedCalls.end()) {
        sig = it->second;
    }
    if (!sig && sema_->types.get(baseType).kind == sema::TypeKind::Incoming) {
        const uint8_t savedTop = regTop_;
        if (expr.isChain) {
            (void)compileConcurrencyCall(baseType, expr.member, nullptr, &expr.args, dst, span, recvReg);
            regTop_ = objSavedTop;
            return dst;
        }
        const uint8_t tmpDst = allocRegs(std::max<uint8_t>(1, slotWidth(sema_->types.get(baseType).inner)));
        (void)compileConcurrencyCall(baseType, expr.member, nullptr, &expr.args, tmpDst, span, recvReg);
        regTop_ = savedTop;
        return dst;
    }
    if (!sig) {
        if (expr.isChain && !expr.hasFlowArgs) {
            if (const FieldLayout* fl = findFieldLayout(baseType, expr.member)) {
                emit(encodeABC(fl->type == sema::kStringType ? OpCode::GetFieldStr : OpCode::GetField,
                               dst, recvReg, fl->slotOffset), span.line);
                regTop_ = objSavedTop;
                return dst;
            }
        }
        reportError("Unresolved cascade method '" + std::string(expr.member) + "'", span);
        regTop_ = objSavedTop;
        return dst;
    }

    const uint8_t savedTop = regTop_;
    const uint8_t callDst = expr.isChain ? dst : allocRegs(std::max<uint8_t>(1, slotWidth(sig->returnType)));
    const bool packVararg = sema_->varargCallSites.contains(&exprNode);

    if (isHandleClass(sig->ownerClass)) {
        compileHostCall(*sig, recvReg, expr.hasFlowArgs ? &expr.args : nullptr, callDst, span, packVararg, exprType(exprNode));
    } else if (!expr.hasFlowArgs) {
        compileZeroArgCall(*sig, recvReg, callDst, span, true, &exprNode);
    } else {
        const bool useVirtual = !sig->isClassManage &&
                                !(sig->decl && (sig->decl->isConstructor || sig->decl->isDestructor)) &&
                                !sig->overrideQualifier.has_value();
        compileMethodCallWithRecv(*sig, recvReg, expr.args, &exprNode, callDst, span, useVirtual, packVararg);
    }
    if (!expr.isChain && sig->returnType == sema::kStringType) {
        emit(encodeABC(OpCode::StrFree, callDst), span.line);
    }
    regTop_ = expr.isChain ? objSavedTop : savedTop;
    return dst;
}

bool Compiler::isThreadClassOrSubclass(const sema::ClassSymbol& cls) const noexcept {
    if (cls.fqn == "kinet.core.Thread") return true;
    std::unordered_set<sema::TypeID> visited;
    auto check = [&](auto&& self, const sema::ClassSymbol* cur) -> bool {
        if (!cur || !visited.insert(cur->typeId).second) return false;
        if (cur->fqn == "kinet.core.Thread") return true;
        for (const sema::TypeID b : cur->bases) {
            if (self(self, sema_->findClassByType(b))) return true;
        }
        return false;
    };
    return check(check, &cls);
}

uint8_t Compiler::concurrencyElemKind(sema::TypeID elemType) const noexcept {
    if (elemType == sema::kStringType) return 1;
    if (elemType == sema::kAnyType) return 0;
    if (isHeapRefType(elemType)) return 2;
    return 0;
}

bool Compiler::isHandleClass(std::string_view clsName) noexcept {
    return clsName == "TaskScope" ||
           clsName == "Tasks" ||
           clsName == "ReflectTarget" ||
           clsName == "ParamMeta" ||
           clsName == "FieldMeta" ||
           clsName == "MethodMeta" ||
           clsName == "TypeMeta" ||
           clsName == "RuntimeParam" ||
           clsName == "RuntimeField" ||
           clsName == "RuntimeMethod" ||
           clsName == "Class" ||
           clsName == "Types" ||
           clsName == "CodeBlock" ||
           clsName == "CodePredicate" ||
           clsName == "CodeExpr" ||
           clsName == "CompileTarget" ||
           clsName == "CompileProject" ||
           clsName == "LockableCompileTarget" ||
           clsName == "ClassManageableCompileTarget" ||
           clsName == "NoGcCompileTarget" ||
           clsName == "CheckRequireCompileTarget" ||
           clsName == "AsyncThreadCompileTarget" ||
           clsName == "CompileClass" ||
           clsName == "CompileField" ||
           clsName == "CompileMethod" ||
           clsName == "CompileParam" ||
           clsName == "CompileVar" ||
           clsName == "CompileStmt" ||
           clsName == "CompileArgument" ||
           clsName == "CompileArgumentBuilder" ||
           clsName == "CompileMethodBuilder" ||
           clsName == "CompileFieldBuilder" ||
           clsName == "CompileConstructorBuilder" ||
           clsName == "CompileDestructorBuilder" ||
           clsName == "CompileClassBuilder";
}

uint8_t Compiler::compileCast(const frontend::Expr& fullExpr,
                              const frontend::CastExpr& expr,
                              uint8_t dst,
                              sema::TypeID expectedType,
                              core::Span span) {
    if (expectedType == sema::kBoolType || expr.binding.has_value()) {
        std::optional<HostFuncId> checkId;
        if (expr.targetType.name == "CompileClass")       checkId = HostFuncId::TargetIsClass;
        else if (expr.targetType.name == "CompileField")  checkId = HostFuncId::TargetIsField;
        else if (expr.targetType.name == "CompileMethod") checkId = HostFuncId::TargetIsMethod;
        else if (expr.targetType.name == "CompileParam")  checkId = HostFuncId::TargetIsParam;
        else if (expr.targetType.name == "CompileVar")    checkId = HostFuncId::TargetIsVar;
        else if (expr.targetType.name == "CompileStmt")   checkId = HostFuncId::TargetIsStmt;
        else if (expr.targetType.name == "LockableCompileTarget")        checkId = HostFuncId::TargetIsLockable;
        else if (expr.targetType.name == "NoGcCompileTarget")            checkId = HostFuncId::TargetIsNoGcCapable;
        else if (expr.targetType.name == "CheckRequireCompileTarget")    checkId = HostFuncId::TargetIsCheckRequireCapable;
        else if (expr.targetType.name == "AsyncThreadCompileTarget")     checkId = HostFuncId::TargetIsAsyncThreadCapable;
        else if (expr.targetType.name == "ClassManageableCompileTarget") checkId = HostFuncId::TargetIsClassManageable;
        if (checkId) {
            const uint8_t savedTop = regTop_;
            const uint8_t srcReg = compileExpr(*expr.expr, dst);
            if (srcReg != dst) emit(encodeABC(OpCode::Mov, dst, srcReg), span.line);
            emit(encodeABx(OpCode::HostCall, dst, static_cast<uint16_t>(*checkId)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        const sema::TypeID fromT = exprType(*expr.expr);
        if (sema_->types.get(fromT).kind == sema::TypeKind::Union) {
            std::optional<sema::TypeID> found;
        if (auto rit = sema_->resolvedTypePatterns.find(&expr.targetType); rit != sema_->resolvedTypePatterns.end()) {
            found = rit->second;
        } else {
            found = sema_->types.lookupByName(expr.targetType.name);
        }
        if (found) {
                const uint8_t savedTop = regTop_;
                const uint8_t srcReg = compileExpr(*expr.expr);
                const uint8_t tagReg = allocRegs(1);
                emitIntConst(tagReg, static_cast<int64_t>(*found), span.line);
                emit(encodeABC(OpCode::CmpEqI64, dst, srcReg, tagReg), span.line);
                regTop_ = savedTop;
                return dst;
            }
        }
        std::optional<sema::TypeID> found;
        if (auto rit = sema_->resolvedTypePatterns.find(&expr.targetType); rit != sema_->resolvedTypePatterns.end()) {
            found = rit->second;
        } else {
            found = sema_->types.lookupByName(expr.targetType.name);
        }
        if (found) {
            if (const ClassLayout* lay = findLayout(*found)) {
                const uint8_t savedTop = regTop_;
                const uint8_t srcReg = compileExpr(*expr.expr);
                if (lay->classIdx <= 255) {
                    emit(encodeABC(OpCode::IsInstance, dst, srcReg, static_cast<uint8_t>(lay->classIdx)), span.line);
                } else {
                    emit(encodeABC(OpCode::Mov, dst, srcReg), span.line);
                    emit(encodeABx(OpCode::IsInstanceWide, dst, static_cast<uint16_t>(lay->classIdx)), span.line);
                }
                regTop_ = savedTop;
                return dst;
            }
            if (sema_->types.get(fromT).kind == sema::TypeKind::Nullable && !expr.targetType.isNullable) {
                const uint8_t savedTop = regTop_;
                const uint8_t srcReg = compileExpr(*expr.expr);
                const size_t nullJmp = emitJump(OpCode::JmpIfFalse, srcReg, span.line);
                emit(encodeABC(OpCode::LoadBool, dst, 1u), span.line);
                const size_t endJmp = emitJump(OpCode::Jmp, 0, span.line);
                patchJump(nullJmp, chunk_->code.size());
                emit(encodeABC(OpCode::LoadBool, dst, 0u), span.line);
                patchJump(endJmp, chunk_->code.size());
                regTop_ = savedTop;
                return dst;
            }
        }
    }

    sema::TypeID fromType = exprType(*expr.expr);
    if (sema_->types.get(fromType).kind == sema::TypeKind::Exceptional) {
        fromType = sema_->types.get(fromType).inner;
    }
    sema::TypeID target = exprType(fullExpr);
    if (target == sema::kErrorType) {
        std::optional<sema::TypeID> found;
        if (auto rit = sema_->resolvedTypePatterns.find(&expr.targetType); rit != sema_->resolvedTypePatterns.end()) {
            found = rit->second;
        } else {
            found = sema_->types.lookupByName(expr.targetType.name);
        }
        if (found) {
            target = *found;
        }
    }

    const uint8_t savedTop = regTop_;
    const uint8_t rawReg = compileExpr(*expr.expr, std::nullopt, fromType);
    const bool isUnionSrc = (sema_->types.get(fromType).kind == sema::TypeKind::Union);
    const uint8_t srcReg = isUnionSrc ? static_cast<uint8_t>(rawReg + 1) : rawReg;

    if (target == sema::kStringType) {
        emitToString(dst, srcReg, isUnionSrc ? target : fromType, span.line);
    } else {
        auto unwrapNull = [&](sema::TypeID tid) {
            while (tid != sema::kErrorType) {
                const auto k = sema_->types.get(tid).kind;
                if (k == sema::TypeKind::Nullable || k == sema::TypeKind::NonNull || k == sema::TypeKind::Exact) {
                    tid = sema_->types.get(tid).inner;
                } else {
                    break;
                }
            }
            return tid;
        };
        const sema::TypeID fromBase = unwrapNull(fromType);
        const sema::TypeID toBase = unwrapNull(target);
        const auto fk = sema_->types.get(fromBase).kind;
        if ((fk == sema::TypeKind::Template || fk == sema::TypeKind::Intersection) &&
            (sema_->types.isNumeric(toBase) || toBase == sema::kBoolType || toBase == sema::kStringType)) {
            if (toBase == sema::kStringType) {
                emit(encodeABC(OpCode::GetFieldStr, dst, srcReg, 0), span.line);
            } else {
                emit(encodeABC(OpCode::GetField, dst, srcReg, 0), span.line);
            }
        } else if (sema_->types.isFloat(toBase) && sema_->types.isInteger(fromBase)) {
            emit(encodeABC(OpCode::I64ToF64, dst, srcReg), span.line);
        } else if (sema_->types.isInteger(toBase) && sema_->types.isFloat(fromBase)) {
            emit(encodeABC(OpCode::F64ToI64, dst, srcReg), span.line);
        } else if (srcReg != dst) {
            const uint8_t w = std::max<uint8_t>(1, slotWidth(target));
            emit(encodeABC(OpCode::MovN, dst, srcReg, w), span.line);
        }
    }

    regTop_ = savedTop;
    return dst;
}

uint16_t Compiler::registerExternFunc(std::string_view symbolName,
                                      std::string_view libPath,
                                      sema::TypeID retType,
                                      const std::vector<sema::TypeID>& paramTypes) {
    auto toFfi = [&](sema::TypeID tid) noexcept -> uint8_t {
        if (tid == sema::kNoneType) return static_cast<uint8_t>(FfiType::Void);
        if (tid == sema::kIntType || tid == sema::kUintType || tid == sema::kShortType ||
            tid == sema::kUshortType || tid == sema::kByteType || tid == sema::kUbyteType ||
            tid == sema::kBoolType) {
            return static_cast<uint8_t>(FfiType::I32);
        }
        if (tid == sema::kLongType || tid == sema::kUlongType) return static_cast<uint8_t>(FfiType::I64);
        if (tid == sema::kFloatType) return static_cast<uint8_t>(FfiType::F32);
        if (tid == sema::kDoubleType) return static_cast<uint8_t>(FfiType::F64);
        if (tid == sema::kStringType) return static_cast<uint8_t>(FfiType::CStr);
        if (sema_->types.get(tid).kind == sema::TypeKind::RawPointer) return static_cast<uint8_t>(FfiType::Ptr);
        return static_cast<uint8_t>(FfiType::I64);
    };
    const uint8_t rt = toFfi(retType);
    std::vector<uint8_t> pts;
    pts.reserve(paramTypes.size());
    for (const sema::TypeID pt : paramTypes) pts.push_back(toFfi(pt));

    for (size_t i = 0; i < module_.externFuncs.size(); ++i) {
        const auto& e = module_.externFuncs[i];
        if (e.symbolName == symbolName && e.libPath == libPath && e.retType == rt && e.paramTypes == pts) {
            return static_cast<uint16_t>(i);
        }
    }
    const uint16_t idx = static_cast<uint16_t>(module_.externFuncs.size());
    module_.externFuncs.push_back(ExternFuncEntry{
        .symbolName = std::string(symbolName),
        .libPath = std::string(libPath),
        .retType = rt,
        .paramTypes = std::move(pts)
    });
    return idx;
}

uint8_t Compiler::compileExternCall(uint16_t extIdx,
                                    sema::TypeID retType,
                                    const std::vector<sema::TypeID>& paramTypes,
                                    const std::vector<frontend::CallArg>* args,
                                    uint8_t dst,
                                    core::Span span) {
    const uint8_t savedTop = regTop_;
    const uint8_t retSlots = slotWidth(retType);
    uint8_t argSlots = 0;
    for (const sema::TypeID pt : paramTypes) {
        argSlots = static_cast<uint8_t>(argSlots + std::max<uint8_t>(1, slotWidth(pt)));
    }
    const uint8_t callBase = allocRegs(std::max<uint8_t>(1, std::max(argSlots, retSlots)));
    uint8_t cursor = callBase;
    if (args) {
        for (size_t i = 0; i < paramTypes.size() && i < args->size(); ++i) {
            const sema::TypeID pt = paramTypes[i];
            const uint8_t w = std::max<uint8_t>(1, slotWidth(pt));
            const uint8_t r = compileExpr(*(*args)[i].value, cursor, pt, false);
            if (r != cursor) {
                if (pt == sema::kStringType) emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                else emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
            }
            cursor = static_cast<uint8_t>(cursor + w);
        }
    }
    emit(encodeABx(OpCode::CallExtern, callBase, extIdx), span.line);
    if (retSlots > 0 && dst != callBase) {
        emit(encodeABC(OpCode::MovN, dst, callBase, retSlots), span.line);
    }
    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileHostCall(const sema::MethodSig& sig,
                                  std::optional<uint8_t> receiverReg,
                                  const std::vector<frontend::CallArg>* args,
                                  uint8_t dst,
                                  core::Span span,
                                  bool packVararg,
                                  sema::TypeID expectedRetType) {
    std::optional<HostFuncId> hostId;
    const std::string_view cls = sig.ownerClass;
    const std::string_view fn = sig.name;
    const auto isClassParam = [&](size_t idx) noexcept -> bool {
        if (idx >= sig.params.size()) return false;
        const std::string_view pName = sema_->types.get(sig.params[idx].type).name;
        return pName == "Class" || pName == "kinet.core.Class";
    };
    const auto isMarkParam = [&](size_t idx) noexcept -> bool {
        if (idx >= sig.params.size()) return false;
        const auto& ti = sema_->types.get(sig.params[idx].type);
        return ti.kind == sema::TypeKind::Mark || ti.name == "Mark" || ti.name == "kinet.core.Mark";
    };

    if (fn == "targetKind")         hostId = HostFuncId::TargetKind;
    else if (fn == "name")          hostId = HostFuncId::TargetGetName;
    else if (fn == "markCount")     hostId = HostFuncId::TargetMarkCount;
    else if (fn == "markIndex")     hostId = HostFuncId::TargetMarkIndex;
    else if (fn == "reportError")   hostId = HostFuncId::TargetReportError;
    else if (fn == "reportWarning") hostId = HostFuncId::TargetReportWarning;
    else if (fn == "hasMark" && (cls == "ReflectTarget" || cls == "CompileTarget" || cls == "CompileProject" ||
             cls == "CompileClass" || cls == "CompileField" || cls == "CompileMethod" || cls == "CompileParam" ||
             cls == "CompileVar" || cls == "CompileStmt" || cls == "Class" || cls == "TypeMeta" ||
             cls == "RuntimeField" || cls == "FieldMeta" || cls == "RuntimeMethod" || cls == "MethodMeta" ||
             cls == "RuntimeParam" || cls == "ParamMeta")) {
        hostId = isClassParam(0) ? HostFuncId::TargetHasMarkClass : HostFuncId::TargetHasMark;
    }
    else if (fn == "getMark") {
        hostId = isClassParam(0) ? HostFuncId::TargetGetMarkClass : HostFuncId::TargetGetMarkStr;
    }
    else if (fn == "getMarks") {
        hostId = sig.params.empty() ? HostFuncId::TargetGetMarks : HostFuncId::TargetGetMarksClass;
    }
    else if (cls == "LockableCompileTarget") {
        if (fn == "isLock")  hostId = HostFuncId::ContractIsLock;
        else if (fn == "setLock") hostId = HostFuncId::ContractSetLock;
    }
    else if (cls == "ClassManageableCompileTarget") {
        if (fn == "isClassManage")  hostId = HostFuncId::ContractIsClassManage;
        else if (fn == "setClassManage") hostId = HostFuncId::ContractSetClassManage;
    }
    else if (cls == "NoGcCompileTarget") {
        if (fn == "isNoGc")  hostId = HostFuncId::ContractIsNoGc;
        else if (fn == "setNoGc") hostId = HostFuncId::ContractSetNoGc;
    }
    else if (cls == "CheckRequireCompileTarget") {
        if (fn == "isCheckRequired")  hostId = HostFuncId::ContractIsCheckRequired;
        else if (fn == "setCheckRequired") hostId = HostFuncId::ContractSetCheckRequired;
    }
    else if (cls == "AsyncThreadCompileTarget") {
        if (fn == "isAsyncThreadApplicate")  hostId = HostFuncId::ContractIsAsyncThreadApplicate;
        else if (fn == "setAsyncThreadApplicate") hostId = HostFuncId::ContractSetAsyncThreadApplicate;
    }
    else if (cls == "CompileProject") {
        if (fn == "classCount")                 hostId = HostFuncId::ProjectClassCount;
        else if (fn == "classes")               hostId = HostFuncId::ProjectGetClasses;
        else if (fn == "findClass")             hostId = HostFuncId::ProjectFindClass;
        else if (fn == "classesWithMark")       hostId = isClassParam(0) ? HostFuncId::ProjectClassesWithMarkClass : HostFuncId::ProjectClassesWithMark;
        else if (fn == "subtypesOf")            hostId = HostFuncId::ProjectSubtypesOf;
        else if (fn == "classBuilder")          hostId = HostFuncId::ProjectClassBuilder;
        else if (fn == "frameBuilder")          hostId = HostFuncId::ProjectFrameBuilder;
        else if (fn == "contractBuilder")       hostId = HostFuncId::ProjectContractBuilder;
        else if (fn == "lambdaContractBuilder") hostId = HostFuncId::ProjectLambdaContractBuilder;
        else if (fn == "templateBuilder")       hostId = HostFuncId::ProjectTemplateBuilder;
        else if (fn == "enumBuilder")           hostId = HostFuncId::ProjectEnumBuilder;
    }
    else if (cls == "Types") {
        if (fn == "tuple")               hostId = HostFuncId::TypesTuple;
        else if (fn == "bit")            hostId = HostFuncId::TypesBit;
        else if (fn == "sbit")           hostId = HostFuncId::TypesSbit;
        else if (fn == "classesWithMark")hostId = HostFuncId::TypesClassesWithMark;
        else if (fn == "forName")        hostId = HostFuncId::TypesForName;
    }
    else if (cls == "CompileClass" || cls == "Class" || cls == "TypeMeta") {
        if (fn == "fqn")                  hostId = HostFuncId::ClassFqn;
        else if (fn == "namespaceName")   hostId = HostFuncId::ClassNamespace;
        else if (fn == "access")          hostId = HostFuncId::TypeAccess;
        else if (fn == "fields")          hostId = HostFuncId::ClassGetFields;
        else if (fn == "methods")         hostId = HostFuncId::ClassGetMethods;
        else if (fn == "constructors")    hostId = HostFuncId::TypeConstructors;
        else if (fn == "parents")         hostId = HostFuncId::TypeParents;
        else if (fn == "contracts")       hostId = HostFuncId::TypeContracts;
        else if (fn == "fieldCount")      hostId = HostFuncId::ClassFieldCount;
        else if (fn == "methodCount")     hostId = HostFuncId::ClassMethodCount;
        else if (fn == "hasField")        hostId = HostFuncId::ClassHasField;
        else if (fn == "hasMethod")       hostId = HostFuncId::ClassHasMethod;
        else if (fn == "getField")        hostId = HostFuncId::TypeGetField;
        else if (fn == "getMethod")       hostId = HostFuncId::TypeGetMethod;
        else if (fn == "getMethods")      hostId = HostFuncId::TypeGetMethods;
        else if (fn == "isFrame")         hostId = HostFuncId::ClassIsFrame;
        else if (fn == "isContract")      hostId = HostFuncId::ClassIsContract;
        else if (fn == "isEnum")          hostId = HostFuncId::ClassIsEnum;
        else if (fn == "isSealed")        hostId = HostFuncId::ClassIsSealed;
        else if (fn == "isAbstract")      hostId = HostFuncId::ClassIsAbstract;
        else if (fn == "isPacked")        hostId = HostFuncId::ClassIsPacked;
        else if (fn == "isLock")          hostId = HostFuncId::ClassIsLock;
        else if (fn == "isNoGc")          hostId = HostFuncId::ClassIsNoGc;
        else if (fn == "isPrimitive")     hostId = HostFuncId::TypeIsPrimitive;
        else if (fn == "sizeOf")          hostId = HostFuncId::TypeSizeOf;
        else if (fn == "isCheckRequired") hostId = HostFuncId::ClassIsCheckRequired;
        else if (fn == "asClass")         hostId = HostFuncId::ClassAsClass;
        else if (fn == "nullable")        hostId = HostFuncId::ClassNullable;
        else if (fn == "array")           hostId = HostFuncId::ClassArray;
        else if (fn == "exceptional")     hostId = HostFuncId::ClassExceptional;
        else if (fn == "exact")           hostId = HostFuncId::ClassExact;
        else if (fn == "or")              hostId = HostFuncId::ClassOr;
        else if (fn == "atPhase")         hostId = HostFuncId::ClassAtPhase;
        else if (fn == "isNullable")      hostId = HostFuncId::ClassIsNullable;
        else if (fn == "isArray")         hostId = HostFuncId::ClassIsArray;
        else if (fn == "isExceptional")   hostId = HostFuncId::ClassIsExceptional;
        else if (fn == "isExact")         hostId = HostFuncId::ClassIsExact;
        else if (fn == "isUnion")         hostId = HostFuncId::ClassIsUnion;
        else if (fn == "isTuple")         hostId = HostFuncId::ClassIsTuple;
        else if (fn == "isPhased")        hostId = HostFuncId::ClassIsPhased;
        else if (fn == "innerType")       hostId = HostFuncId::ClassInnerType;
        else if (fn == "elementTypes")    hostId = HostFuncId::ClassElementTypes;
        else if (fn == "equals")          hostId = HostFuncId::ClassEquals;
        else if (cls == "Class" && fn == "fieldsWithMark")  hostId = HostFuncId::ClassFieldsWithMark;
        else if (cls == "Class" && fn == "methodsWithMark") hostId = HostFuncId::ClassMethodsWithMark;
        else if (cls == "Class" && fn == "newPrototype")    hostId = HostFuncId::ClassNewPrototype;
        else if (cls == "Class" && fn == "newInstance") {
            const uint8_t savedTop = regTop_;
            const uint8_t w = allocRegs(2);
            if (receiverReg) {
                emit(encodeABC(OpCode::Mov, w, *receiverReg), span.line);
            } else {
                emit(encodeAsBx(OpCode::LoadI16, w, 0), span.line);
            }
            emit(encodeABx(OpCode::HostCall, w, static_cast<uint16_t>(HostFuncId::ClassNewInstance)), span.line);
            emit(encodeABC(OpCode::Mov, dst, w), span.line);
            emit(encodeABC(OpCode::CallDyn, w, static_cast<uint8_t>(w + 1)), span.line);

            if (expectedRetType != sema::kErrorType) {
                const sema::TypeInfo& expInfo = sema_->types.get(expectedRetType);
                const sema::TypeID innerTid = sema_->types.unwrapExact(
                    expInfo.kind == sema::TypeKind::Nullable ? expInfo.inner : expectedRetType);
                if (const ClassLayout* lay = findLayout(innerTid)) {
                    const uint8_t chkReg = allocRegs(1);
                    if (lay->classIdx <= 255) {
                        emit(encodeABC(OpCode::IsInstance, chkReg, dst, static_cast<uint8_t>(lay->classIdx)), span.line);
                    } else {
                        emit(encodeABC(OpCode::Mov, chkReg, dst), span.line);
                        emit(encodeABx(OpCode::IsInstanceWide, chkReg, static_cast<uint16_t>(lay->classIdx)), span.line);
                    }
                    emit(encodeAsBx(OpCode::JmpIfTrue, chkReg, 1), span.line);
                    emit(encodeABC(OpCode::LoadNull, dst), span.line);
                }
            }
            regTop_ = savedTop;
            return dst;
        }
        else if (fn == "setNoGc")            hostId = HostFuncId::ClassSetNoGc;
        else if (fn == "setLock")            hostId = HostFuncId::ClassSetLock;
        else if (fn == "setCheckRequired")   hostId = HostFuncId::ClassSetCheckRequired;
        else if (fn == "setPacked")          hostId = HostFuncId::ClassSetPacked;
        else if (fn == "setSealed")          hostId = HostFuncId::ClassSetSealed;
        else if (fn == "setAccess")          hostId = HostFuncId::ClassSetAccess;
        else if (fn == "setMemoryColor")     hostId = HostFuncId::ClassSetMemoryColor;
        else if (fn == "addMark")            hostId = isClassParam(0) ? HostFuncId::ClassAddMarkClass : (isMarkParam(0) ? HostFuncId::ClassAddMarkObj : HostFuncId::ClassAddMarkStr);
        else if (fn == "removeField")        hostId = HostFuncId::ClassRemoveField;
        else if (fn == "removeMethod")       hostId = (sig.params.size() == 1 && sig.params[0].type == sema::kStringType) ? HostFuncId::ClassRemoveMethodStr : HostFuncId::ClassRemoveMethodHandle;
        else if (fn == "addContract")        hostId = HostFuncId::ClassAddContract;
        else if (fn == "addParent")          hostId = HostFuncId::ClassAddParent;
        else if (fn == "methodBuilder")      hostId = HostFuncId::ClassMethodBuilder;
        else if (fn == "fieldBuilder")       hostId = HostFuncId::ClassFieldBuilder;
        else if (fn == "constructorBuilder") hostId = HostFuncId::ClassConstructorBuilder;
        else if (fn == "destructorBuilder")  hostId = HostFuncId::ClassDestructorBuilder;
        else if (fn == "register")           hostId = HostFuncId::ClassRegister;
    }
    else if (cls == "CompileField" || cls == "RuntimeField" || cls == "FieldMeta") {
        if (fn == "ownerClass")          hostId = HostFuncId::FieldOwnerClassObj;
        else if (fn == "type")           hostId = HostFuncId::FieldTypeObj;
        else if (fn == "typeName")       hostId = HostFuncId::FieldTypeName;
        else if (fn == "access")         hostId = HostFuncId::FieldAccess;
        else if (fn == "memoryColor")    hostId = HostFuncId::FieldMemoryColor;
        else if (fn == "isLock")         hostId = HostFuncId::FieldIsLock;
        else if (fn == "isEmbody")       hostId = HostFuncId::FieldIsEmbody;
        else if (fn == "isClassManage")  hostId = HostFuncId::FieldIsClassManage;
        else if (fn == "isChain")        hostId = HostFuncId::FieldIsChain;
        else if (fn == "methodBuilder")  hostId = HostFuncId::ClassMethodBuilder;
        else if (fn == "hasInitializer") hostId = HostFuncId::FieldHasInitializer;
        else if (cls == "RuntimeField" && fn == "getValue")  hostId = HostFuncId::FieldGetValue;
        else if (cls == "RuntimeField" && fn == "setValue")  hostId = HostFuncId::FieldSetValue;
        else if (cls == "RuntimeField" && fn == "getString") hostId = HostFuncId::FieldGetString;
        else if (cls == "RuntimeField" && fn == "setString") hostId = HostFuncId::FieldSetString;
        else if (fn == "setLock")        hostId = HostFuncId::FieldSetLock;
        else if (fn == "setClassManage") hostId = HostFuncId::FieldSetClassManage;
        else if (fn == "setAccess")      hostId = HostFuncId::FieldSetAccess;
        else if (fn == "setMemoryColor") hostId = HostFuncId::FieldSetMemoryColor;
        else if (fn == "setType")        hostId = HostFuncId::FieldSetType;
        else if (fn == "setInitializer") hostId = HostFuncId::FieldSetInitializer;
        else if (fn == "addMark")        hostId = isMarkParam(0) ? HostFuncId::FieldAddMarkObj : HostFuncId::FieldAddMarkClass;
        else if (fn == "select")         hostId = sig.params.empty() ? HostFuncId::FieldSelectZero : HostFuncId::FieldSelect;
        else if (fn == "set")            hostId = (sig.params.size() == 1) ? HostFuncId::FieldSetZero : HostFuncId::FieldSet;
        else if (fn == "register")       hostId = HostFuncId::FieldRegister;
    }
    else if (cls == "CompileMethod" || cls == "RuntimeMethod" || cls == "MethodMeta") {
        if (fn == "ownerClass")                  hostId = HostFuncId::MethodOwnerClassObj;
        else if (fn == "returnType")             hostId = HostFuncId::MethodReturnTypeObj;
        else if (fn == "returnTypeName")         hostId = HostFuncId::MethodReturnTypeName;
        else if (fn == "access")                 hostId = HostFuncId::MethodAccess;
        else if (fn == "unifier")                hostId = HostFuncId::MethodUnifier;
        else if (fn == "paramCount")             hostId = HostFuncId::MethodParamCount;
        else if (fn == "params")                 hostId = HostFuncId::MethodGetParams;
        else if (fn == "isLock")                 hostId = HostFuncId::MethodIsLock;
        else if (fn == "isEmbody")               hostId = HostFuncId::MethodIsEmbody;
        else if (fn == "isClassManage")          hostId = HostFuncId::MethodIsClassManage;
        else if (fn == "isNoGc")                 hostId = HostFuncId::MethodIsNoGc;
        else if (fn == "isAsync")                hostId = HostFuncId::MethodIsAsync;
        else if (fn == "isLazy")                 hostId = HostFuncId::MethodIsLazy;
        else if (fn == "isConstructor")          hostId = HostFuncId::MethodIsConstructor;
        else if (fn == "isDestructor")           hostId = HostFuncId::MethodIsDestructor;
        else if (fn == "isAsyncThreadApplicate") hostId = HostFuncId::MethodIsAsyncThreadApplicate;
        else if (fn == "isAutoProviding")        hostId = HostFuncId::MethodIsAutoProviding;
        else if (fn == "setNoGc")                hostId = HostFuncId::MethodSetNoGc;
        else if (fn == "setLock")                hostId = HostFuncId::MethodSetLock;
        else if (fn == "setClassManage")         hostId = HostFuncId::MethodSetClassManage;
        else if (fn == "setAsyncThreadApplicate")hostId = HostFuncId::MethodSetAsyncThreadApplicate;
        else if (fn == "setAutoProviding")       hostId = HostFuncId::MethodSetAutoProviding;
        else if (fn == "setAccess")              hostId = HostFuncId::MethodSetAccess;
        else if (fn == "setUnifier")             hostId = HostFuncId::MethodSetUnifier;
        else if (fn == "setReturnType")          hostId = HostFuncId::MethodSetReturnType;
        else if (fn == "appendArguments")        hostId = HostFuncId::MethodAppendArgs;
        else if (fn == "addArgument")            hostId = HostFuncId::MethodAddArg;
        else if (fn == "addRequire")             hostId = HostFuncId::MethodAddRequire;
        else if (fn == "addEnsure")              hostId = HostFuncId::MethodAddEnsure;
        else if (fn == "addDefer")               hostId = HostFuncId::MethodAddDefer;
        else if (fn == "prependBody")            hostId = HostFuncId::MethodPrependBody;
        else if (fn == "appendBody")             hostId = HostFuncId::MethodAppendBody;
        else if (fn == "replaceBody")            hostId = HostFuncId::MethodReplaceBody;
        else if (fn == "register")               hostId = HostFuncId::MethodRegister;
        else if (fn == "isAllowInfinite")        hostId = HostFuncId::MethodIsAllowInfinite;
        else if (fn == "setAllowInfinite")       hostId = HostFuncId::MethodSetAllowInfinite;
        else if (fn == "invoke" && cls == "RuntimeMethod") {
            const uint8_t savedTop = regTop_;
            const uint8_t w = allocRegs(17);
            if (receiverReg) {
                emit(encodeABC(OpCode::Mov, w, *receiverReg), span.line);
            } else {
                emit(encodeAsBx(OpCode::LoadI16, w, 0), span.line);
            }
            if (args && !args->empty() && (*args)[0].value) {
                const uint8_t tReg = compileExpr(*(*args)[0].value, static_cast<uint8_t>(w + 1), sema::kAnyType, false);
                if (tReg != static_cast<uint8_t>(w + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(w + 1), tReg), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(w + 1)), span.line);
            }
            if (args && args->size() >= 2 && (*args)[1].value) {
                const uint8_t aReg = compileExpr(*(*args)[1].value, static_cast<uint8_t>(w + 2), sema::kAnyType, false);
                if (aReg != static_cast<uint8_t>(w + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(w + 2), aReg), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(w + 2)), span.line);
            }
            emit(encodeABx(OpCode::HostCall, w, static_cast<uint16_t>(HostFuncId::MethodInvoke)), span.line);
            emit(encodeABC(OpCode::CallDyn, w, static_cast<uint8_t>(w + 16)), span.line);
            emit(encodeABC(OpCode::Mov, dst, w), span.line);
            regTop_ = savedTop;
            return dst;
        }
        else if (fn == "invokeStr" && cls == "RuntimeMethod") {
            const uint8_t savedTop = regTop_;
            const uint8_t w = allocRegs(17);
            if (receiverReg) {
                emit(encodeABC(OpCode::Mov, w, *receiverReg), span.line);
            } else {
                emit(encodeAsBx(OpCode::LoadI16, w, 0), span.line);
            }
            if (args && !args->empty() && (*args)[0].value) {
                const uint8_t tReg = compileExpr(*(*args)[0].value, static_cast<uint8_t>(w + 1), sema::kAnyType, false);
                if (tReg != static_cast<uint8_t>(w + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(w + 1), tReg), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(w + 1)), span.line);
            }
            if (args && args->size() >= 2 && (*args)[1].value) {
                const uint8_t sReg = compileExpr(*(*args)[1].value, static_cast<uint8_t>(w + 2), sema::kStringType, false);
                if (sReg != static_cast<uint8_t>(w + 2)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(w + 2), sReg), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(w + 2), 0, span.line);
            }
            emit(encodeABx(OpCode::HostCall, w, static_cast<uint16_t>(HostFuncId::MethodInvokeStr)), span.line);
            emit(encodeABC(OpCode::CallDyn, w, static_cast<uint8_t>(w + 16)), span.line);
            emit(encodeABC(OpCode::Mov, dst, w), span.line);
            regTop_ = savedTop;
            return dst;
        }
        else if (fn == "newInstance" && cls == "RuntimeMethod") {
            const uint8_t savedTop = regTop_;
            const uint8_t w = allocRegs(17);
            if (receiverReg) {
                emit(encodeABC(OpCode::Mov, w, *receiverReg), span.line);
            } else {
                emit(encodeAsBx(OpCode::LoadI16, w, 0), span.line);
            }
            if (args && !args->empty() && (*args)[0].value) {
                const uint8_t aReg = compileExpr(*(*args)[0].value, static_cast<uint8_t>(w + 1), sema::kAnyType, false);
                if (aReg != static_cast<uint8_t>(w + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(w + 1), aReg), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(w + 1)), span.line);
            }
            emit(encodeABx(OpCode::HostCall, w, static_cast<uint16_t>(HostFuncId::MethodNewInstance)), span.line);
            emit(encodeABC(OpCode::CallDyn, w, static_cast<uint8_t>(w + 16)), span.line);
            emit(encodeABC(OpCode::Mov, dst, w), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }
    else if (cls == "CompileParam" || cls == "RuntimeParam" || cls == "ParamMeta") {
        if (fn == "ownerMethod")                 hostId = HostFuncId::ParamOwnerMethod;
        else if (fn == "type")                   hostId = HostFuncId::ParamTypeObj;
        else if (fn == "typeName")               hostId = HostFuncId::ParamTypeName;
        else if (fn == "memoryColor")            hostId = HostFuncId::ParamMemoryColor;
        else if (fn == "isLock")                 hostId = HostFuncId::ParamIsLock;
        else if (fn == "isLink")                 hostId = HostFuncId::ParamIsLink;
        else if (fn == "isProvided")             hostId = HostFuncId::ParamIsProvided;
        else if (fn == "hasDefault")             hostId = HostFuncId::ParamHasDefault;
        else if (fn == "isAsyncThreadApplicate") hostId = HostFuncId::ParamIsAsyncThreadApplicate;
        else if (fn == "setLock")                hostId = HostFuncId::ParamSetLock;
        else if (fn == "setAsyncThreadApplicate")hostId = HostFuncId::ParamSetAsyncThreadApplicate;
        else if (fn == "select")                 hostId = sig.params.empty() ? HostFuncId::ParamSelectZero : HostFuncId::ParamSelect;
        else if (fn == "set")                    hostId = (sig.params.size() == 1) ? HostFuncId::ParamSetZero : HostFuncId::ParamSet;
    }
    else if (cls == "CompileVar") {
        if (fn == "type")                hostId = HostFuncId::VarTypeObj;
        else if (fn == "typeName")       hostId = HostFuncId::VarTypeName;
        else if (fn == "isLock")         hostId = HostFuncId::VarIsLock;
        else if (fn == "isCheckRequired")hostId = HostFuncId::VarIsCheckRequired;
        else if (fn == "isUsed")         hostId = HostFuncId::VarIsUsed;
        else if (fn == "setLock")        hostId = HostFuncId::VarSetLock;
        else if (fn == "setCheckRequired")hostId = HostFuncId::VarSetCheckRequired;
    }
    else if (cls == "CompileStmt") {
        if (fn == "isLoop")            hostId = HostFuncId::StmtIsLoop;
        else if (fn == "isFullSplit")  hostId = HostFuncId::StmtIsFullSplit;
        else if (fn == "setFullSplit")     hostId = HostFuncId::StmtSetFullSplit;
        else if (fn == "isAllowInfinite")  hostId = HostFuncId::StmtIsAllowInfinite;
        else if (fn == "setAllowInfinite") hostId = HostFuncId::StmtSetAllowInfinite;
    }
    else if (cls == "CompileArgumentBuilder") {
        if (fn == "setType")              hostId = HostFuncId::ArgBuilderSetType;
        else if (fn == "setName")         hostId = HostFuncId::ArgBuilderSetName;
        else if (fn == "setDefaultValue") hostId = HostFuncId::ArgBuilderSetDefaultValue;
        else if (fn == "setLock")         hostId = HostFuncId::ArgBuilderSetLock;
        else if (fn == "setLink")         hostId = HostFuncId::ArgBuilderSetLink;
        else if (fn == "setCopy")         hostId = HostFuncId::ArgBuilderSetCopy;
        else if (fn == "setProvided")     hostId = HostFuncId::ArgBuilderSetProvided;
        else if (fn == "setMemoryColor")  hostId = HostFuncId::ArgBuilderSetMemoryColor;
        else if (fn == "addMark")         hostId = isMarkParam(0) ? HostFuncId::ArgBuilderAddMarkObj : HostFuncId::ArgBuilderAddMark;
        else if (fn == "build")           hostId = HostFuncId::ArgBuilderBuild;
    }
    else if (cls == "CompileArgument") {
        if (fn == "builder")          hostId = HostFuncId::ArgBuilderCreate;
        else if (fn == "of")          hostId = (sig.params.size() == 2) ? HostFuncId::ArgBuilderOfClassName : HostFuncId::ArgBuilderOfClass;
        else if (fn == "name")        hostId = HostFuncId::ArgGetName;
        else if (fn == "type")        hostId = HostFuncId::ArgGetType;
        else if (fn == "isLock")      hostId = HostFuncId::ArgIsLock;
        else if (fn == "isLink")      hostId = HostFuncId::ArgIsLink;
        else if (fn == "isProvided")  hostId = HostFuncId::ArgIsProvided;
        else if (fn == "hasDefault")  hostId = HostFuncId::ArgHasDefault;
        else if (fn == "memoryColor") hostId = HostFuncId::ArgMemoryColor;
        else if (fn == "select")      hostId = sig.params.empty() ? HostFuncId::ArgSelectZero : HostFuncId::ArgSelect;
        else if (fn == "set")         hostId = (sig.params.size() == 1) ? HostFuncId::ArgSetZero : HostFuncId::ArgSet;
    }
    else if (cls == "CompileMethodBuilder") {
        if (fn == "setName")               hostId = HostFuncId::MethodBuilderSetName;
        else if (fn == "setAccess")        hostId = HostFuncId::MethodBuilderSetAccess;
        else if (fn == "setReturnType")    hostId = HostFuncId::MethodBuilderSetReturnType;
        else if (fn == "setUnifier")       hostId = HostFuncId::MethodBuilderSetUnifier;
        else if (fn == "setNoGc")          hostId = HostFuncId::MethodBuilderSetNoGc;
        else if (fn == "setLock")          hostId = HostFuncId::MethodBuilderSetLock;
        else if (fn == "setClassManage")   hostId = HostFuncId::MethodBuilderSetClassManage;
        else if (fn == "setLazy")          hostId = HostFuncId::MethodBuilderSetLazy;
        else if (fn == "setAsync")         hostId = HostFuncId::MethodBuilderSetAsync;
        else if (fn == "setEmbody")        hostId = HostFuncId::MethodBuilderSetEmbody;
        else if (fn == "setAutoProviding") hostId = HostFuncId::MethodBuilderSetAutoProviding;
        else if (fn == "setOverrideFor")   hostId = HostFuncId::MethodBuilderSetOverrideFor;
        else if (fn == "requirePhases")    hostId = HostFuncId::MethodBuilderRequirePhases;
        else if (fn == "appendArguments")  hostId = HostFuncId::MethodBuilderAppendArgs;
        else if (fn == "addArgument")      hostId = HostFuncId::MethodBuilderAddArg;
        else if (fn == "addRequire")       hostId = HostFuncId::MethodBuilderAddRequire;
        else if (fn == "addEnsure")        hostId = HostFuncId::MethodBuilderAddEnsure;
        else if (fn == "addDefer")         hostId = HostFuncId::MethodBuilderAddDefer;
        else if (fn == "addMark")          hostId = isMarkParam(0) ? HostFuncId::MethodBuilderAddMarkObj : HostFuncId::MethodBuilderAddMark;
        else if (fn == "body")             hostId = HostFuncId::MethodBuilderBody;
        else if (fn == "build")            hostId = HostFuncId::MethodBuilderBuild;
    }
    else if (cls == "CompileFieldBuilder") {
        if (fn == "setName")             hostId = HostFuncId::FieldBuilderSetName;
        else if (fn == "setType")        hostId = HostFuncId::FieldBuilderSetType;
        else if (fn == "setAccess")      hostId = HostFuncId::FieldBuilderSetAccess;
        else if (fn == "setMemoryColor") hostId = HostFuncId::FieldBuilderSetMemoryColor;
        else if (fn == "setLock")        hostId = HostFuncId::FieldBuilderSetLock;
        else if (fn == "setEmbody")      hostId = HostFuncId::FieldBuilderSetEmbody;
        else if (fn == "setClassManage") hostId = HostFuncId::FieldBuilderSetClassManage;
        else if (fn == "setInitializer") hostId = HostFuncId::FieldBuilderSetInitializer;
        else if (fn == "aliasTo")        hostId = HostFuncId::FieldBuilderAliasTo;
        else if (fn == "addMark")        hostId = isMarkParam(0) ? HostFuncId::FieldBuilderAddMarkObj : HostFuncId::FieldBuilderAddMark;
        else if (fn == "build")          hostId = HostFuncId::FieldBuilderBuild;
    }
    else if (cls == "CompileConstructorBuilder") {
        if (fn == "setAccess")            hostId = HostFuncId::CtorBuilderSetAccess;
        else if (fn == "setUnifier")      hostId = HostFuncId::CtorBuilderSetUnifier;
        else if (fn == "setNoGc")         hostId = HostFuncId::CtorBuilderSetNoGc;
        else if (fn == "setClassManage")  hostId = HostFuncId::CtorBuilderSetClassManage;
        else if (fn == "appendArguments") hostId = HostFuncId::CtorBuilderAppendArgs;
        else if (fn == "addArgument")     hostId = HostFuncId::CtorBuilderAddArg;
        else if (fn == "addRequire")      hostId = HostFuncId::CtorBuilderAddRequire;
        else if (fn == "constructBase")   hostId = (sig.params.size() == 2) ? HostFuncId::CtorBuilderConstructBaseArgs : HostFuncId::CtorBuilderConstructBase;
        else if (fn == "body")            hostId = HostFuncId::CtorBuilderBody;
        else if (fn == "build")           hostId = HostFuncId::CtorBuilderBuild;
    }
    else if (cls == "CompileDestructorBuilder") {
        if (fn == "setNoGc")    hostId = HostFuncId::DtorBuilderSetNoGc;
        else if (fn == "body")  hostId = HostFuncId::DtorBuilderBody;
        else if (fn == "build") hostId = HostFuncId::DtorBuilderBuild;
    }
    else if (cls == "CompileClassBuilder") {
        if (fn == "setName")             hostId = HostFuncId::ClassBuilderSetName;
        else if (fn == "setNamespace")   hostId = HostFuncId::ClassBuilderSetNamespace;
        else if (fn == "setAccess")      hostId = HostFuncId::ClassBuilderSetAccess;
        else if (fn == "setMemoryColor") hostId = HostFuncId::ClassBuilderSetMemoryColor;
        else if (fn == "setSealed")      hostId = HostFuncId::ClassBuilderSetSealed;
        else if (fn == "setLock")        hostId = HostFuncId::ClassBuilderSetLock;
        else if (fn == "setNoGc")        hostId = HostFuncId::ClassBuilderSetNoGc;
        else if (fn == "setPacked")      hostId = HostFuncId::ClassBuilderSetPacked;
        else if (fn == "addParent")      hostId = HostFuncId::ClassBuilderAddParent;
        else if (fn == "addContract")    hostId = HostFuncId::ClassBuilderAddContract;
        else if (fn == "addMark")        hostId = isMarkParam(0) ? HostFuncId::ClassBuilderAddMarkObj : HostFuncId::ClassBuilderAddMark;
        else if (fn == "addEnumEntry")   hostId = HostFuncId::ClassBuilderAddEnumEntry;
        else if (fn == "addField")       hostId = HostFuncId::ClassBuilderAddField;
        else if (fn == "addMethod")      hostId = HostFuncId::ClassBuilderAddMethod;
        else if (fn == "build")          hostId = HostFuncId::ClassBuilderBuild;
    }

    if (!hostId) {
        reportError("Unknown host method '" + std::string(cls) + "::" + std::string(fn) + "'", span);
        return dst;
    }

    const uint8_t savedTop = regTop_;
    const uint8_t retSlots = slotWidth(sig.returnType);
    uint8_t argSlots = 0;
    for (const auto& p : sig.params) {
        argSlots = static_cast<uint8_t>(argSlots + slotWidth(p.type));
    }

    const uint8_t callBase = allocRegs(std::max<uint8_t>(static_cast<uint8_t>(1 + argSlots), std::max<uint8_t>(1, retSlots)));
    if (receiverReg) {
        emit(encodeABC(OpCode::Mov, callBase, *receiverReg), span.line);
    } else {
        emit(encodeAsBx(OpCode::LoadI16, callBase, 0), span.line);
    }
    std::vector<uint8_t> stringArgRegs;

    if (args) {
        std::vector<const frontend::Expr*> ordered(sig.params.size(), nullptr);
        if (packVararg && !sig.params.empty()) {
            const size_t fixedCount = sig.params.size() - 1;
            for (size_t i = 0; i < fixedCount && i < args->size(); ++i) {
                if (!isDefaultPlaceholder(*(*args)[i].value)) {
                    ordered[i] = (*args)[i].value.get();
                }
            }
        } else {
            for (size_t i = 0; i < args->size(); ++i) {
                size_t pIdx = i;
                if ((*args)[i].name) {
                    for (size_t p = 0; p < sig.params.size(); ++p) {
                        if (sig.params[p].name == *(*args)[i].name) { pIdx = p; break; }
                    }
                }
                if (pIdx < ordered.size() && !isDefaultPlaceholder(*(*args)[i].value)) {
                    ordered[pIdx] = (*args)[i].value.get();
                }
            }
        }

        uint8_t cursor = static_cast<uint8_t>(callBase + 1);
        for (size_t p = 0; p < sig.params.size(); ++p) {
            if (packVararg && p + 1 == sig.params.size()) {
                const size_t fixedCount = sig.params.size() - 1;
                const size_t varCount = (args->size() > fixedCount) ? (args->size() - fixedCount) : 0;
                const sema::TypeID elemType = sema_->types.get(sig.params[p].type).inner;
                const uint8_t elemSlots = std::max<uint8_t>(1, slotWidth(elemType));
                const bool isRefElem = isHeapRefType(elemType);
                const uint8_t flags = static_cast<uint8_t>(
                    (elemSlots & kArrSlotsMask) |
                    (elemType == sema::kStringType ? kArrFlagString : 0u) |
                    (isRefElem ? kArrFlagRef : 0u));
                const uint8_t arrSaved = regTop_;
                const uint8_t lenReg = allocRegs(1);
                emitIntConst(lenReg, static_cast<int64_t>(varCount), span.line);
                emit(encodeABC(OpCode::NewArr, cursor, lenReg, flags), span.line);
                const uint8_t idxReg = allocRegs(1);
                for (size_t vi = 0; vi < varCount; ++vi) {
                    const uint8_t elemSaved = regTop_;
                    emitIntConst(idxReg, static_cast<int64_t>(vi), span.line);
                    const uint8_t valReg = compileExpr(*(*args)[fixedCount + vi].value, std::nullopt, elemType, false);
                    emit(encodeABC(OpCode::ArrSet, cursor, idxReg, valReg), span.line);
                    if (elemType == sema::kStringType && valReg >= elemSaved) {
                        emit(encodeABC(OpCode::StrFree, valReg), span.line);
                    }
                    regTop_ = elemSaved;
                }
                regTop_ = arrSaved;
                cursor = static_cast<uint8_t>(cursor + 1);
                continue;
            }
            const frontend::Expr* argExpr = ordered[p]
                ? ordered[p]
                : (sig.params[p].defaultValueExpr
                    ? sig.params[p].defaultValueExpr
                    : (sig.decl && p < sig.decl->params.size() ? sig.decl->params[p].defaultValue.get() : nullptr));
            const uint8_t w = slotWidth(sig.params[p].type);
            if (argExpr) {
                const uint8_t r = compileExpr(*argExpr, cursor, sig.params[p].type, false);
                if (r != cursor) {
                    if (sig.params[p].type == sema::kStringType) {
                        emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                    } else {
                        emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
                    }
                }
                if (sig.params[p].type == sema::kStringType) {
                    stringArgRegs.push_back(cursor);
                }
            }
            cursor = static_cast<uint8_t>(cursor + w);
        }
    }

    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(*hostId)), span.line);

    for (const uint8_t sReg : stringArgRegs) {
        if (retSlots == 0 || sReg >= callBase + retSlots) {
            emit(encodeABC(OpCode::StrFree, sReg), span.line);
        }
    }
    if (retSlots > 0 && dst != callBase) {
        emit(encodeABC(OpCode::MovN, dst, callBase, retSlots), span.line);
    }

    regTop_ = savedTop;
    return dst;
}

uint8_t Compiler::compileConcurrencyCall(sema::TypeID objType,
                                         std::string_view methodName,
                                         const frontend::Expr* objExpr,
                                         const std::vector<frontend::CallArg>* args,
                                         uint8_t dst,
                                         core::Span span,
                                         std::optional<uint8_t> precompiledObjReg) {
    const sema::TypeInfo& info = sema_->types.get(objType);
    const uint8_t savedTop = regTop_;
    const uint8_t objReg = precompiledObjReg ? *precompiledObjReg : (objExpr ? compileExpr(*objExpr) : 0);

    if (info.kind == sema::TypeKind::Channel) {
        const uint8_t elemW = std::max<uint8_t>(1, slotWidth(info.inner));
        if (methodName == "send") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + elemW));
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            if (args && !args->empty()) {
                const uint8_t valReg = static_cast<uint8_t>(callBase + 1);
                const uint8_t r = compileExpr(*(*args)[0].value, valReg, info.inner, isHeapRefType(info.inner));
                if (r != valReg) {
                    if (info.inner == sema::kStringType) emit(encodeABC(OpCode::StrClone, valReg, r), span.line);
                    else emit(encodeABC(OpCode::MovN, valReg, r, elemW), span.line);
                }
                if (const auto* id = std::get_if<frontend::IdentExpr>(&(*args)[0].value->node)) {
                    if (LocalVar* lv = findLocal(id->name); lv && lv->isOwnedHeap) {
                        emit(encodeABC(OpCode::LoadNull, lv->reg), span.line);
                    }
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ChannelSend)), span.line);
            if (info.inner == sema::kStringType) {
                emit(encodeABC(OpCode::StrFree, static_cast<uint8_t>(callBase + 1)), span.line);
            }
            regTop_ = savedTop;
            return dst;
        }
        if (methodName == "receive") {
            const uint8_t callBase = allocRegs(std::max<uint8_t>(2, elemW));
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            uint16_t exClsIdx = 0xFFFFu;
            if (auto exTid = sema_->types.lookupByFqn("kinet.core.ChannelClosedException")) {
                if (const ClassLayout* exLay = findLayout(*exTid)) exClsIdx = exLay->classIdx;
            }
            emitIntConst(static_cast<uint8_t>(callBase + 1), static_cast<int64_t>(exClsIdx), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ChannelReceive)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, elemW), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (methodName == "tryReceive") {
            const uint8_t callBase = allocRegs(elemW);
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ChannelTryReceive)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, elemW), span.line);
            regTop_ = savedTop;
            return dst;
        }
        HostFuncId hid = HostFuncId::ChannelClose;
        if (methodName == "isClosed")  hid = HostFuncId::ChannelIsClosed;
        else if (methodName == "size") hid = HostFuncId::ChannelSize;
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
        if (methodName != "close" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }

    if (info.kind == sema::TypeKind::RawPointer) {
        auto rawElemKind = [](sema::TypeID tid) noexcept -> int64_t {
            if (tid == sema::kByteType) return 0;
            if (tid == sema::kUbyteType) return 1;
            if (tid == sema::kShortType) return 2;
            if (tid == sema::kUshortType) return 3;
            if (tid == sema::kIntType) return 4;
            if (tid == sema::kUintType) return 5;
            if (tid == sema::kLongType) return 6;
            if (tid == sema::kUlongType) return 7;
            if (tid == sema::kFloatType) return 8;
            if (tid == sema::kDoubleType) return 9;
            if (tid == sema::kBoolType) return 10;
            return 7;
        };
        auto rawElemBytes = [](sema::TypeID tid) noexcept -> int64_t {
            if (tid == sema::kByteType || tid == sema::kUbyteType || tid == sema::kBoolType) return 1;
            if (tid == sema::kShortType || tid == sema::kUshortType) return 2;
            if (tid == sema::kIntType || tid == sema::kUintType || tid == sema::kFloatType) return 4;
            return 8;
        };
        if (methodName == "isNull" || methodName == "address" || methodName == "free") {
            const HostFuncId hid = (methodName == "isNull") ? HostFuncId::RawPtrIsNull
                : (methodName == "address" ? HostFuncId::RawPtrAddress : HostFuncId::RawPtrFree);
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (methodName != "free" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (methodName == "read") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), rawElemKind(info.inner), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::RawPtrRead)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (methodName == "write") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), rawElemKind(info.inner), span.line);
            if (args && !args->empty()) {
                const uint8_t vr = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), info.inner, false);
                if (vr != static_cast<uint8_t>(callBase + 2)) {
                    emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), vr), span.line);
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::RawPtrWrite)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (methodName == "offset") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), rawElemBytes(info.inner), span.line);
            if (args && !args->empty()) {
                const uint8_t cr = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kLongType, false);
                if (cr != static_cast<uint8_t>(callBase + 2)) {
                    emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), cr), span.line);
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::RawPtrOffset)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (info.kind == sema::TypeKind::Shared) {
        const uint8_t elemW = std::max<uint8_t>(1, slotWidth(info.inner));
        if (methodName == "get") {
            const uint8_t callBase = allocRegs(elemW);
            emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::SharedGet)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, elemW), span.line);
            regTop_ = savedTop;
            return dst;
        }
        const HostFuncId hid = (methodName == "clone") ? HostFuncId::SharedClone : HostFuncId::SharedRefCount;
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }

    const uint8_t elemW = std::max<uint8_t>(1, slotWidth(info.inner));
    if (methodName == "wait") {
        const uint8_t callBase = allocRegs(elemW);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingWait)), span.line);
        if (elemW > 0 && dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, elemW), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "isFailed") {
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingIsFailed)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "waitTimeout") {
        const uint8_t callBase = allocRegs(std::max<uint8_t>(2, elemW));
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kLongType);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        } else {
            emitIntConst(static_cast<uint8_t>(callBase + 1), 0, span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingWaitTimeout)), span.line);
        if (elemW > 0 && dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, elemW), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "orTimeout") {
        const uint8_t callBase = allocRegs(2);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kLongType);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        } else {
            emitIntConst(static_cast<uint8_t>(callBase + 1), 0, span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingOrTimeout)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "cancel") {
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingCancel)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "isCancelled") {
        const uint8_t callBase = allocRegs(1);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingIsCancelled)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "complete") {
        const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + elemW));
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), info.inner);
            if (r != static_cast<uint8_t>(callBase + 1)) {
                if (info.inner == sema::kStringType) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), r), span.line);
                else emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(callBase + 1), r, elemW), span.line);
            }
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingComplete)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "fail") {
        const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots));
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        if (args && !args->empty()) {
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kStringType);
            if (r != static_cast<uint8_t>(callBase + 1)) {
                emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), r), span.line);
            }
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingFail)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "then") {
        const uint8_t callBase = allocRegs(6);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        sema::TypeID outInner = sema::kAnyType;
        if (args && !args->empty()) {
            const sema::TypeID fnT = exprType(*(*args)[0].value);
            if (const sema::ClassSymbol* fCls = sema_->findClassByType(fnT)) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") { outInner = m.returnType; break; }
                }
            }
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), fnT, false);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        }
        const std::string applyKey = "apply^0#" + std::to_string(info.inner);
        const uint16_t applyVslot = module_.getOrCreateVtableSlot(applyKey);
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(applyVslot), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 3), concurrencyElemKind(outInner), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 4), (outInner == sema::kNoneType) ? 0 : std::max<uint8_t>(1, slotWidth(outInner)), span.line);
        if (args && args->size() >= 2) {
            const uint8_t pr = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 5));
            if (pr != static_cast<uint8_t>(callBase + 5)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 5), pr), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 5)), span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingThen)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "thenCompose") {
        const uint8_t callBase = allocRegs(6);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        sema::TypeID outInner = sema::kAnyType;
        if (args && !args->empty()) {
            const sema::TypeID fnT = exprType(*(*args)[0].value);
            if (const sema::ClassSymbol* fCls = sema_->findClassByType(fnT)) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") {
                        const sema::TypeInfo& ri = sema_->types.get(m.returnType);
                        if (ri.kind == sema::TypeKind::Incoming) outInner = ri.inner;
                        break;
                    }
                }
            }
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), fnT, false);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        }
        const std::string applyKey = "apply^0#" + std::to_string(info.inner);
        const uint16_t applyVslot = module_.getOrCreateVtableSlot(applyKey);
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(applyVslot), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 3), concurrencyElemKind(outInner), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 4), (outInner == sema::kNoneType) ? 0 : std::max<uint8_t>(1, slotWidth(outInner)), span.line);
        if (args && args->size() >= 2) {
            const uint8_t pr = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 5));
            if (pr != static_cast<uint8_t>(callBase + 5)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 5), pr), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 5)), span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingThenCompose)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "thenAccept") {
        const uint8_t callBase = allocRegs(4);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        if (args && !args->empty()) {
            const sema::TypeID fnT = exprType(*(*args)[0].value);
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), fnT, false);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        }
        const std::string acceptKey = "accept^0#" + std::to_string(info.inner);
        const uint16_t acceptVslot = module_.getOrCreateVtableSlot(acceptKey);
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(acceptVslot), span.line);
        if (args && args->size() >= 2) {
            const uint8_t pr = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 3));
            if (pr != static_cast<uint8_t>(callBase + 3)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 3), pr), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 3)), span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingThenAccept)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "catchError") {
        const uint8_t callBase = allocRegs(4);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        if (args && !args->empty()) {
            const sema::TypeID fnT = exprType(*(*args)[0].value);
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), fnT, false);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        }
        const std::string applyKey = "apply^0#" + std::to_string(sema::kStringType);
        const uint16_t applyVslot = module_.getOrCreateVtableSlot(applyKey);
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(applyVslot), span.line);
        if (args && args->size() >= 2) {
            const uint8_t pr = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 3));
            if (pr != static_cast<uint8_t>(callBase + 3)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 3), pr), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 3)), span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingCatchError)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "whenComplete") {
        const uint8_t callBase = allocRegs(4);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        if (args && !args->empty()) {
            const sema::TypeID fnT = exprType(*(*args)[0].value);
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), fnT, false);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        }
        const std::string acceptKey = "accept^0#" + std::to_string(info.inner) + "," + std::to_string(sema::kStringType);
        const uint16_t acceptVslot = module_.getOrCreateVtableSlot(acceptKey);
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(acceptVslot), span.line);
        if (args && args->size() >= 2) {
            const uint8_t pr = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 3));
            if (pr != static_cast<uint8_t>(callBase + 3)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 3), pr), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 3)), span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingWhenComplete)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "handle") {
        const uint8_t callBase = allocRegs(6);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        sema::TypeID outInner = sema::kAnyType;
        if (args && !args->empty()) {
            const sema::TypeID fnT = exprType(*(*args)[0].value);
            if (const sema::ClassSymbol* fCls = sema_->findClassByType(fnT)) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") { outInner = m.returnType; break; }
                }
            }
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), fnT, false);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        }
        const std::string applyKey = "apply^0#" + std::to_string(info.inner) + "," + std::to_string(sema::kStringType);
        const uint16_t applyVslot = module_.getOrCreateVtableSlot(applyKey);
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(applyVslot), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 3), concurrencyElemKind(outInner), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 4), (outInner == sema::kNoneType) ? 0 : std::max<uint8_t>(1, slotWidth(outInner)), span.line);
        if (args && args->size() >= 2) {
            const uint8_t pr = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 5));
            if (pr != static_cast<uint8_t>(callBase + 5)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 5), pr), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 5)), span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingHandle)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    if (methodName == "thenCombine") {
        const uint8_t callBase = allocRegs(7);
        emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
        sema::TypeID otherInner = sema::kAnyType;
        sema::TypeID outInner = sema::kAnyType;
        if (args && !args->empty()) {
            const sema::TypeID ot = exprType(*(*args)[0].value);
            if (sema_->types.get(ot).kind == sema::TypeKind::Incoming) otherInner = sema_->types.get(ot).inner;
            const uint8_t r0 = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1));
            if (r0 != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r0), span.line);
        }
        if (args && args->size() >= 2) {
            const sema::TypeID fnT = exprType(*(*args)[1].value);
            if (const sema::ClassSymbol* fCls = sema_->findClassByType(fnT)) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") { outInner = m.returnType; break; }
                }
            }
            const uint8_t r1 = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 2), fnT, false);
            if (r1 != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), r1), span.line);
        }
        const std::string applyKey = "apply^0#" + std::to_string(info.inner) + "," + std::to_string(otherInner);
        const uint16_t applyVslot = module_.getOrCreateVtableSlot(applyKey);
        emitIntConst(static_cast<uint8_t>(callBase + 3), static_cast<int64_t>(applyVslot), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 4), concurrencyElemKind(outInner), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 5), (outInner == sema::kNoneType) ? 0 : std::max<uint8_t>(1, slotWidth(outInner)), span.line);
        if (args && args->size() >= 3) {
            const uint8_t pr = compileExpr(*(*args)[2].value, static_cast<uint8_t>(callBase + 6));
            if (pr != static_cast<uint8_t>(callBase + 6)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 6), pr), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 6)), span.line);
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingThenCombine)), span.line);
        if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        regTop_ = savedTop;
        return dst;
    }
    const uint8_t callBase = allocRegs(1);
    emit(encodeABC(OpCode::Mov, callBase, objReg), span.line);
    emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::IncomingIsReady)), span.line);
    if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
    regTop_ = savedTop;
    return dst;
}

std::optional<uint8_t> Compiler::tryCompileConcurrencyIntrinsic(const sema::MethodSig& sig,
                                                                std::optional<uint8_t> receiverReg,
                                                                const std::vector<frontend::CallArg>* args,
                                                                uint8_t dst,
                                                                core::Span span) {
    const std::string_view cls = sig.ownerClass;
    const std::string_view fn = sig.name;

    if (cls == "File") {
        const uint8_t savedTop = regTop_;
        auto ioExClsIdx = [&]() -> int64_t {
            if (auto exTid = sema_->types.lookupByFqn("kinet.io.IOException")) {
                if (const ClassLayout* exLay = findLayout(*exTid)) return static_cast<int64_t>(exLay->classIdx);
            }
            return 0xFFFF;
        };
        if (fn == "path") {
            const uint8_t callBase = allocRegs(kStringSlots);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FilePath)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "exists") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FileExists)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "size" || fn == "remove") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            const HostFuncId hid = (fn == "size") ? HostFuncId::FileSize : HostFuncId::FileRemove;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "readAll") {
            const uint8_t callBase = allocRegs(kStringSlots + 1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FileReadAll)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, static_cast<uint8_t>(kStringSlots + 1)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "write" || fn == "append") {
            const uint8_t callBase = allocRegs(2 + kStringSlots);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 2)) {
                    emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
                }
            }
            const HostFuncId hid = (fn == "write") ? HostFuncId::FileWrite : HostFuncId::FileAppend;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "openReader") {
            uint16_t rClsIdx = 0xFFFFu;
            if (auto rTid = sema_->types.lookupByFqn("kinet.io.FileReader")) {
                if (const ClassLayout* rLay = findLayout(*rTid)) rClsIdx = rLay->classIdx;
            }
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(rClsIdx), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FileOpenReader)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "openWriter") {
            uint16_t wClsIdx = 0xFFFFu;
            if (auto wTid = sema_->types.lookupByFqn("kinet.io.FileWriter")) {
                if (const ClassLayout* wLay = findLayout(*wTid)) wClsIdx = wLay->classIdx;
            }
            const uint8_t callBase = allocRegs(4);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(wClsIdx), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 3), sema::kBoolType);
                if (r != static_cast<uint8_t>(callBase + 3)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 3), r), span.line);
            } else {
                emit(encodeABC(OpCode::LoadBool, static_cast<uint8_t>(callBase + 3), 0), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FileOpenWriter)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "FileReader") {
        const uint8_t savedTop = regTop_;
        auto ioExClsIdx = [&]() -> int64_t {
            if (auto exTid = sema_->types.lookupByFqn("kinet.io.IOException")) {
                if (const ClassLayout* exLay = findLayout(*exTid)) return static_cast<int64_t>(exLay->classIdx);
            }
            return 0xFFFF;
        };
        if (fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FileReaderClose)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "readAll") {
            const uint8_t callBase = allocRegs(kStringSlots + 1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FileReaderReadAll)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, static_cast<uint8_t>(kStringSlots + 1)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "read") {
            const uint8_t callBase = allocRegs(kStringSlots + 1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kIntType);
                if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), r), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 2), 4096, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::FileReaderRead)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, static_cast<uint8_t>(kStringSlots + 1)), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "FileWriter") {
        const uint8_t savedTop = regTop_;
        auto ioExClsIdx = [&]() -> int64_t {
            if (auto exTid = sema_->types.lookupByFqn("kinet.io.IOException")) {
                if (const ClassLayout* exLay = findLayout(*exTid)) return static_cast<int64_t>(exLay->classIdx);
            }
            return 0xFFFF;
        };
        if (fn == "flush" || fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            const HostFuncId hid = (fn == "flush") ? HostFuncId::FileWriterFlush : HostFuncId::FileWriterClose;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "write" || fn == "append") {
            const uint8_t callBase = allocRegs(2 + kStringSlots);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ioExClsIdx(), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 2)) {
                    emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
                }
            }
            const HostFuncId hid = (fn == "write") ? HostFuncId::FileWriterWrite : HostFuncId::FileWriterAppend;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "TcpSocket") {
        const uint8_t savedTop = regTop_;
        int64_t exClsIdx = 0xFFFF;
        if (auto exTid = sema_->types.lookupByFqn("kinet.net.SocketException")) {
            if (const ClassLayout* exLay = findLayout(*exTid)) exClsIdx = static_cast<int64_t>(exLay->classIdx);
        }
        if (fn == "connect") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(4 + kStringSlots));
            int64_t sockClsIdx = 0xFFFF;
            if (auto sTid = sema_->types.lookupByFqn("kinet.net.TcpSocket")) {
                if (const ClassLayout* sLay = findLayout(*sTid)) sockClsIdx = static_cast<int64_t>(sLay->classIdx);
            }
            emitIntConst(callBase, sockClsIdx, span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), exClsIdx, span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
            } else {
                emit(encodeABx(OpCode::LoadKStr, static_cast<uint8_t>(callBase + 2), module_.constants.addString("")), span.line);
            }
            const uint8_t portReg = static_cast<uint8_t>(callBase + 2 + kStringSlots);
            if (args && args->size() >= 2) {
                const uint8_t r = compileExpr(*(*args)[1].value, portReg, sema::kIntType);
                if (r != portReg) emit(encodeABC(OpCode::Mov, portReg, r), span.line);
            } else {
                emitIntConst(portReg, 0, span.line);
            }
            const uint8_t toReg = static_cast<uint8_t>(portReg + 1);
            if (args && args->size() >= 3) {
                const uint8_t r = compileExpr(*(*args)[2].value, toReg, sema::kIntType);
                if (r != toReg) emit(encodeABC(OpCode::Mov, toReg, r), span.line);
            } else {
                emitIntConst(toReg, 5000, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TcpConnect)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "isOpen") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TcpIsOpen)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TcpClose)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "send") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), exClsIdx, span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TcpSend)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "sendBytes") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), exClsIdx, span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2));
                if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), r), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 2)), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TcpSendBytes)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "recv") {
            const uint8_t callBase = allocRegs(std::max<uint8_t>(static_cast<uint8_t>(kStringSlots + 1), 3));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), exClsIdx, span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kIntType);
                if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), r), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 2), 4096, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TcpRecv)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, static_cast<uint8_t>(kStringSlots + 1)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "recvBytes") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), exClsIdx, span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kIntType);
                if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), r), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 2), 4096, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TcpRecvBytes)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "HttpClient") {
        const uint8_t savedTop = regTop_;
        if (fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpClientClose)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "get" || fn == "post" || fn == "request") {
            int64_t exClsIdx = 0xFFFF;
            if (auto exTid = sema_->types.lookupByFqn("kinet.net.http.HttpException")) {
                if (const ClassLayout* exLay = findLayout(*exTid)) exClsIdx = static_cast<int64_t>(exLay->classIdx);
            }
            int64_t respClsIdx = 0xFFFF;
            if (auto rTid = sema_->types.lookupByFqn("kinet.net.http.HttpResponse")) {
                if (const ClassLayout* rLay = findLayout(*rTid)) respClsIdx = static_cast<int64_t>(rLay->classIdx);
            }
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(3 + 4 * kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), exClsIdx, span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 2), respClsIdx, span.line);

            const uint8_t mReg = static_cast<uint8_t>(callBase + 3);
            const uint8_t uReg = static_cast<uint8_t>(callBase + 3 + kStringSlots);
            const uint8_t bReg = static_cast<uint8_t>(callBase + 3 + 2 * kStringSlots);
            const uint8_t ctReg = static_cast<uint8_t>(callBase + 3 + 3 * kStringSlots);

            auto compileStrOrDefault = [&](size_t argIdx, uint8_t targetReg, std::string_view defVal) {
                if (args && argIdx < args->size()) {
                    const uint8_t r = compileExpr(*(*args)[argIdx].value, targetReg, sema::kStringType);
                    if (r != targetReg) emit(encodeABC(OpCode::StrClone, targetReg, r), span.line);
                } else {
                    const uint16_t kIdx = module_.constants.addString(std::string(defVal));
                    emit(encodeABx(OpCode::LoadKStr, targetReg, kIdx), span.line);
                }
            };

            if (fn == "get") {
                const uint16_t kGet = module_.constants.addString("GET");
                emit(encodeABx(OpCode::LoadKStr, mReg, kGet), span.line);
                compileStrOrDefault(0, uReg, "");
                compileStrOrDefault(1, bReg, "");
                compileStrOrDefault(2, ctReg, "text/plain");
            } else if (fn == "post") {
                const uint16_t kPost = module_.constants.addString("POST");
                emit(encodeABx(OpCode::LoadKStr, mReg, kPost), span.line);
                compileStrOrDefault(0, uReg, "");
                compileStrOrDefault(1, bReg, "");
                compileStrOrDefault(2, ctReg, "text/plain");
            } else {
                compileStrOrDefault(0, mReg, "GET");
                compileStrOrDefault(1, uReg, "");
                compileStrOrDefault(2, bReg, "");
                compileStrOrDefault(3, ctReg, "text/plain");
            }

            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpClientRequest)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "HttpResponse") {
        const uint8_t savedTop = regTop_;
        if (fn == "status") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpResponseStatus)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "body") {
            const uint8_t callBase = allocRegs(kStringSlots);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpResponseBody)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "header") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), r), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpResponseHeader)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "HttpServer") {
        const uint8_t savedTop = regTop_;
        if (fn == "port") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpServerPort)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "get" || fn == "post" || fn == "route") {
            std::string handleKey = "handle^0#";
            if (auto ctxTid = sema_->types.lookupByFqn("kinet.net.http.HttpContext")) {
                handleKey += std::to_string(*ctxTid);
            }
            const uint16_t handleVslot = module_.getOrCreateVtableSlot(handleKey);
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(3 + 2 * kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);

            const size_t patIdx = (fn == "route") ? 1 : 0;
            const size_t hIdx = (fn == "route") ? 2 : 1;
            if (args && hIdx < args->size()) {
                const uint8_t hr = compileExpr(*(*args)[hIdx].value, static_cast<uint8_t>(callBase + 1), sig.params[hIdx].type);
                if (hr != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), hr), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 1)), span.line);
            }
            emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(handleVslot), span.line);

            const uint8_t mReg = static_cast<uint8_t>(callBase + 3);
            const uint8_t pReg = static_cast<uint8_t>(callBase + 3 + kStringSlots);
            if (fn == "get") {
                const uint16_t kGet = module_.constants.addString("GET");
                emit(encodeABx(OpCode::LoadKStr, mReg, kGet), span.line);
            } else if (fn == "post") {
                const uint16_t kPost = module_.constants.addString("POST");
                emit(encodeABx(OpCode::LoadKStr, mReg, kPost), span.line);
            } else if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, mReg, sema::kStringType);
                if (r != mReg) emit(encodeABC(OpCode::StrClone, mReg, r), span.line);
            }

            if (args && patIdx < args->size()) {
                const uint8_t r = compileExpr(*(*args)[patIdx].value, pReg, sema::kStringType);
                if (r != pReg) emit(encodeABC(OpCode::StrClone, pReg, r), span.line);
            } else {
                const uint16_t kRoot = module_.constants.addString("/");
                emit(encodeABx(OpCode::LoadKStr, pReg, kRoot), span.line);
            }

            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpServerRoute)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "registerController") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sig.params[0].type);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 1)), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpServerRegisterController)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "start" || fn == "listen") {
            int64_t ctxClsIdx = 0xFFFF;
            if (auto ctxTid = sema_->types.lookupByFqn("kinet.net.http.HttpContext")) {
                if (const ClassLayout* ctxLay = findLayout(*ctxTid)) ctxClsIdx = static_cast<int64_t>(ctxLay->classIdx);
            }
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), ctxClsIdx, span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpServerStart)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "stop") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpServerStop)), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "HttpContext") {
        const uint8_t savedTop = regTop_;
        if (fn == "method" || fn == "path" || fn == "body") {
            const uint8_t callBase = allocRegs(kStringSlots);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            const HostFuncId hid = (fn == "method") ? HostFuncId::HttpContextMethod
                                 : (fn == "path")   ? HostFuncId::HttpContextPath
                                                    : HostFuncId::HttpContextBody;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "header" || fn == "query" || fn == "param") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), r), span.line);
            }
            const HostFuncId hid = (fn == "header") ? HostFuncId::HttpContextHeader
                                 : (fn == "query")  ? HostFuncId::HttpContextQuery
                                                    : HostFuncId::HttpContextParam;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "status") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 1), 200, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpContextStatus)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "setHeader") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + 2 * kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && args->size() >= 1) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), r), span.line);
            }
            if (args && args->size() >= 2) {
                const uint8_t r = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 1 + kStringSlots), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 1 + kStringSlots)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1 + kStringSlots), r), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpContextSetHeader)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "text" || fn == "json") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), r), span.line);
            }
            const HostFuncId hid = (fn == "text") ? HostFuncId::HttpContextText : HostFuncId::HttpContextJson;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "send") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && args->size() >= 1) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 1), 200, span.line);
            }
            if (args && args->size() >= 2) {
                const uint8_t r = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::HttpContextSend)), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    auto dbClassIdx = [&](std::string_view fqn) -> int64_t {
        if (auto tid = sema_->types.lookupByFqn(fqn)) {
            if (const ClassLayout* lay = findLayout(*tid)) return static_cast<int64_t>(lay->classIdx);
        }
        return 0xFFFF;
    };

    if (cls == "Database") {
        const uint8_t savedTop = regTop_;
        if (fn == "openSqlite" || fn == "open") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
            emitIntConst(callBase, dbClassIdx("kinet.db.SqlException"), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.Connection"), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 2)) {
                    emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
                }
            } else {
                const uint16_t kMem = module_.constants.addString(":memory:");
                emit(encodeABx(OpCode::LoadKStr, static_cast<uint8_t>(callBase + 2), kMem), span.line);
            }
            const HostFuncId hid = (fn == "openSqlite") ? HostFuncId::DbOpenSqlite : HostFuncId::DbOpenUrl;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "openMysql") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(3 + 4 * kStringSlots));
            emitIntConst(callBase, dbClassIdx("kinet.db.SqlException"), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.Connection"), span.line);
            const uint8_t portReg = static_cast<uint8_t>(callBase + 2);
            const uint8_t hostReg = static_cast<uint8_t>(callBase + 3);
            const uint8_t userReg = static_cast<uint8_t>(callBase + 3 + kStringSlots);
            const uint8_t passReg = static_cast<uint8_t>(callBase + 3 + 2 * kStringSlots);
            const uint8_t dbReg   = static_cast<uint8_t>(callBase + 3 + 3 * kStringSlots);

            if (args && args->size() == 1) {
                // Overload taking `DbConfig` frame
                const sema::TypeID cfgTid = exprType(*(*args)[0].value);
                const ClassLayout* cfgLay = findLayout(cfgTid);
                const uint8_t cfgReg = compileExpr(*(*args)[0].value, std::nullopt, cfgTid);
                auto readCfgField = [&](std::string_view fname, uint8_t outReg, bool isStr) {
                    if (cfgLay) {
                        if (auto fit = cfgLay->fields.find(fname); fit != cfgLay->fields.end()) {
                            emit(encodeABC(isStr ? OpCode::GetFieldStr : OpCode::GetField,
                                           outReg, cfgReg, static_cast<uint8_t>(fit->second.slotOffset)), span.line);
                            return;
                        }
                    }
                    if (isStr) {
                        const uint16_t ke = module_.constants.addString("");
                        emit(encodeABx(OpCode::LoadKStr, outReg, ke), span.line);
                    } else {
                        emitIntConst(outReg, 3306, span.line);
                    }
                };
                readCfgField("port", portReg, false);
                readCfgField("host", hostReg, true);
                readCfgField("user", userReg, true);
                readCfgField("password", passReg, true);
                readCfgField("database", dbReg, true);
            } else {
                auto compileStrArg = [&](size_t idx, uint8_t outReg, std::string_view defVal) {
                    if (args && idx < args->size()) {
                        const uint8_t r = compileExpr(*(*args)[idx].value, outReg, sema::kStringType);
                        if (r != outReg) emit(encodeABC(OpCode::StrClone, outReg, r), span.line);
                    } else {
                        const uint16_t k = module_.constants.addString(std::string(defVal));
                        emit(encodeABx(OpCode::LoadKStr, outReg, k), span.line);
                    }
                };
                compileStrArg(0, hostReg, "127.0.0.1");
                if (args && args->size() > 1) {
                    const uint8_t rp = compileExpr(*(*args)[1].value, portReg, sema::kIntType);
                    if (rp != portReg) emit(encodeABC(OpCode::Mov, portReg, rp), span.line);
                } else {
                    emitIntConst(portReg, 3306, span.line);
                }
                compileStrArg(2, userReg, "root");
                compileStrArg(3, passReg, "");
                compileStrArg(4, dbReg, "");
            }

            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbOpenMysql)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Connection") {
        const uint8_t savedTop = regTop_;
        if (fn == "isOpen" || fn == "lastInsertId" || fn == "changes" || fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            const HostFuncId hid = (fn == "isOpen")       ? HostFuncId::DbConnIsOpen
                                 : (fn == "lastInsertId") ? HostFuncId::DbConnLastInsertId
                                 : (fn == "changes")      ? HostFuncId::DbConnChanges
                                                          : HostFuncId::DbConnClose;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (fn != "close" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "execute") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.SqlException"), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 2)) {
                    emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbConnExecute)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "query" || fn == "prepare") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(3 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.SqlException"), span.line);
            const int64_t outCls = dbClassIdx(fn == "query" ? "kinet.db.ResultSet" : "kinet.db.PreparedStatement");
            emitIntConst(static_cast<uint8_t>(callBase + 2), outCls, span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 3), sema::kStringType);
                if (r != static_cast<uint8_t>(callBase + 3)) {
                    emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 3), r), span.line);
                }
            }
            const HostFuncId hid = (fn == "query") ? HostFuncId::DbConnQuery : HostFuncId::DbConnPrepare;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "beginTransaction") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.SqlException"), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 2), dbClassIdx("kinet.db.Transaction"), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbConnBeginTx)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "PreparedStatement") {
        const uint8_t savedTop = regTop_;
        if (fn == "bindInt" || fn == "bindLong" || fn == "bindDouble" || fn == "bindBool") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && args->size() >= 1) {
                const uint8_t r0 = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r0 != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r0), span.line);
            }
            if (args && args->size() >= 2) {
                const sema::TypeID vt = (fn == "bindLong") ? sema::kLongType
                                      : (fn == "bindDouble") ? sema::kDoubleType
                                      : (fn == "bindBool") ? sema::kBoolType : sema::kIntType;
                const uint8_t r1 = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 2), vt);
                if (r1 != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), r1), span.line);
            }
            const HostFuncId hid = (fn == "bindLong")   ? HostFuncId::DbStmtBindLong
                                 : (fn == "bindDouble") ? HostFuncId::DbStmtBindDouble
                                 : (fn == "bindBool")   ? HostFuncId::DbStmtBindBool
                                                        : HostFuncId::DbStmtBindInt;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "bindString") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && args->size() >= 1) {
                const uint8_t r0 = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r0 != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r0), span.line);
            }
            if (args && args->size() >= 2) {
                const uint8_t r1 = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (r1 != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r1), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbStmtBindString)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "bindNull") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r0 = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r0 != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r0), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbStmtBindNull)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "clearBindings" || fn == "reset" || fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            const HostFuncId hid = (fn == "clearBindings") ? HostFuncId::DbStmtClearBindings
                                 : (fn == "reset")         ? HostFuncId::DbStmtReset
                                                           : HostFuncId::DbStmtClose;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (fn == "clearBindings" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "executeUpdate") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.SqlException"), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbStmtExecuteUpdate)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "executeQuery") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.SqlException"), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 2), dbClassIdx("kinet.db.ResultSet"), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbStmtExecuteQuery)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "ResultSet") {
        const uint8_t savedTop = regTop_;
        if (fn == "next" || fn == "columnCount" || fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            const HostFuncId hid = (fn == "next") ? HostFuncId::DbResultNext
                                 : (fn == "columnCount") ? HostFuncId::DbResultColCount
                                                         : HostFuncId::DbResultClose;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (fn != "close" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "columnName") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(std::max<size_t>(2, kStringSlots)));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r0 = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r0 != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r0), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbResultColName)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "isNull" || fn == "getInt" || fn == "getLong" || fn == "getDouble" || fn == "getBool" || fn == "getString") {
            const bool byName = (!sig.params.empty() && sig.params[0].type == sema::kStringType);
            const uint8_t retW = (fn == "getString") ? kStringSlots : 1;
            const uint8_t argW = byName ? kStringSlots : 1;
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(std::max<uint8_t>(retW, 1 + argW)));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const sema::TypeID at = byName ? sema::kStringType : sema::kIntType;
                const uint8_t r0 = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), at);
                if (r0 != static_cast<uint8_t>(callBase + 1)) {
                    if (byName) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 1), r0), span.line);
                    else emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r0), span.line);
                }
            }
            HostFuncId hid = HostFuncId::DbResultIsNullIdx;
            if (fn == "isNull")        hid = byName ? HostFuncId::DbResultIsNullName : HostFuncId::DbResultIsNullIdx;
            else if (fn == "getInt")   hid = byName ? HostFuncId::DbResultGetIntName : HostFuncId::DbResultGetIntIdx;
            else if (fn == "getLong")  hid = byName ? HostFuncId::DbResultGetLongName : HostFuncId::DbResultGetLongIdx;
            else if (fn == "getDouble")hid = byName ? HostFuncId::DbResultGetDoubleName : HostFuncId::DbResultGetDoubleIdx;
            else if (fn == "getBool")  hid = byName ? HostFuncId::DbResultGetBoolName : HostFuncId::DbResultGetBoolIdx;
            else if (fn == "getString")hid = byName ? HostFuncId::DbResultGetStringName : HostFuncId::DbResultGetStringIdx;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) {
                if (retW > 1) emit(encodeABC(OpCode::MovN, dst, callBase, retW), span.line);
                else emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            }
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Transaction") {
        const uint8_t savedTop = regTop_;
        if (fn == "commit" || fn == "rollback") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.SqlException"), span.line);
            const HostFuncId hid = (fn == "commit") ? HostFuncId::DbTxCommit : HostFuncId::DbTxRollback;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "savepoint" || fn == "rollbackTo" || fn == "releaseSavepoint") {
            const uint8_t callBase = allocRegs(2 + kStringSlots);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 1), dbClassIdx("kinet.db.SqlException"), span.line);
            if (args && !args->empty() && (*args)[0].value) {
                const uint8_t rName = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                if (rName != static_cast<uint8_t>(callBase + 2)) {
                    emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), rName), span.line);
                }
            }
            const HostFuncId hid = (fn == "savepoint") ? HostFuncId::DbTxSavepoint
                                 : (fn == "rollbackTo") ? HostFuncId::DbTxRollbackTo
                                 : HostFuncId::DbTxReleaseSavepoint;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, 2), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::DbTxClose)), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Console") {
        const uint8_t savedTop = regTop_;
        std::optional<HostFuncId> hid;
        uint8_t retSlots = 1;
        if (fn == "read") { hid = HostFuncId::ConsoleRead; retSlots = kStringSlots; }
        else if (fn == "readLine") { hid = HostFuncId::ConsoleReadLine; retSlots = kStringSlots; }
        else if (fn == "readInt") hid = HostFuncId::ConsoleReadInt;
        else if (fn == "readLong") hid = HostFuncId::ConsoleReadLong;
        else if (fn == "readDouble") hid = HostFuncId::ConsoleReadDouble;
        else if (fn == "readBool") hid = HostFuncId::ConsoleReadBool;
        if (hid) {
            const uint8_t callBase = allocRegs(retSlots);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(*hid)), span.line);
            if (dst != callBase) {
                if (retSlots > 1) emit(encodeABC(OpCode::MovN, dst, callBase, retSlots), span.line);
                else emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            }
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "PrintWriter") {
        const uint8_t savedTop = regTop_;
        if (fn == "flush" || fn == "close") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(fn == "flush" ? HostFuncId::PrintWriterFlush : HostFuncId::PrintWriterClose)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "print" || fn == "println") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(2 + kStringSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            int64_t typeTag = 3;
            if (args && !args->empty()) {
                sema::TypeID aType = exprType(*(*args)[0].value);
                if (sema_->types.get(aType).kind == sema::TypeKind::Exceptional) aType = sema_->types.get(aType).inner;
                if (aType == sema::kStringType) {
                    typeTag = 3;
                    const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2), sema::kStringType);
                    if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + 2), r), span.line);
                } else {
                    if (sema_->types.isFloat(aType)) typeTag = 1;
                    else if (aType == sema::kBoolType) typeTag = 2;
                    else typeTag = 0;
                    const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 2));
                    if (r != static_cast<uint8_t>(callBase + 2)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2), r), span.line);
                }
            } else {
                const uint16_t kEmpty = module_.constants.addString("");
                emit(encodeABx(OpCode::LoadKStr, static_cast<uint8_t>(callBase + 2), kEmpty), span.line);
            }
            emitIntConst(static_cast<uint8_t>(callBase + 1), typeTag, span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(fn == "print" ? HostFuncId::PrintWriterPrint : HostFuncId::PrintWriterPrintln)), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Scanner") {
        const uint8_t savedTop = regTop_;
        std::optional<HostFuncId> hid;
        uint8_t retSlots = 1;
        if (fn == "close") { hid = HostFuncId::ScannerClose; retSlots = 0; }
        else if (fn == "hasNext") hid = HostFuncId::ScannerHasNext;
        else if (fn == "next") { hid = HostFuncId::ScannerNext; retSlots = kStringSlots; }
        else if (fn == "nextLine") { hid = HostFuncId::ScannerNextLine; retSlots = kStringSlots; }
        else if (fn == "nextInt") hid = HostFuncId::ScannerNextInt;
        else if (fn == "nextLong") hid = HostFuncId::ScannerNextLong;
        else if (fn == "nextDouble") hid = HostFuncId::ScannerNextDouble;
        else if (fn == "nextBool") hid = HostFuncId::ScannerNextBool;
        if (hid) {
            const uint8_t callBase = allocRegs(std::max<uint8_t>(1, retSlots));
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(*hid)), span.line);
            if (retSlots > 0 && dst != callBase) {
                if (retSlots > 1) emit(encodeABC(OpCode::MovN, dst, callBase, retSlots), span.line);
                else emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            }
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Math" && (sig.params.empty() || sig.params[0].type == sema::kDoubleType)) {
        const uint8_t savedTop = regTop_;
        std::optional<HostFuncId> hid;
        uint8_t nArgs = 1;
        if (fn == "sqrt") hid = HostFuncId::MathSqrt;
        else if (fn == "cbrt") hid = HostFuncId::MathCbrt;
        else if (fn == "pow") { hid = HostFuncId::MathPow; nArgs = 2; }
        else if (fn == "exp") hid = HostFuncId::MathExp;
        else if (fn == "log") hid = HostFuncId::MathLog;
        else if (fn == "log10") hid = HostFuncId::MathLog10;
        else if (fn == "log2") hid = HostFuncId::MathLog2;
        else if (fn == "floor") hid = HostFuncId::MathFloor;
        else if (fn == "ceil") hid = HostFuncId::MathCeil;
        else if (fn == "round") hid = HostFuncId::MathRound;
        else if (fn == "sin") hid = HostFuncId::MathSin;
        else if (fn == "cos") hid = HostFuncId::MathCos;
        else if (fn == "tan") hid = HostFuncId::MathTan;
        else if (fn == "asin") hid = HostFuncId::MathAsin;
        else if (fn == "acos") hid = HostFuncId::MathAcos;
        else if (fn == "atan") hid = HostFuncId::MathAtan;
        else if (fn == "atan2") { hid = HostFuncId::MathAtan2; nArgs = 2; }
        else if (fn == "hypot") { hid = HostFuncId::MathHypot; nArgs = 2; }
        else if (fn == "random") { hid = HostFuncId::MathRandom; nArgs = 0; }
        if (hid) {
            const uint8_t callBase = allocRegs(std::max<uint8_t>(1, nArgs));
            for (uint8_t i = 0; i < nArgs; ++i) {
                if (args && i < args->size()) {
                    const uint8_t r = compileExpr(*(*args)[i].value, static_cast<uint8_t>(callBase + i), sig.params[i].type);
                    if (r != static_cast<uint8_t>(callBase + i)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + i), r), span.line);
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(*hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Arrays" && fn == "arraycopy" && args && args->size() == 5) {
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(5);
        for (size_t i = 0; i < 5; ++i) {
            const sema::TypeID expectedT = (i == 0 || i == 2) ? sema::kAnyType : sema::kIntType;
            const uint8_t r = compileExpr(*(*args)[i].value, static_cast<uint8_t>(callBase + i), expectedT);
            if (r != static_cast<uint8_t>(callBase + i)) {
                emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + i), r), span.line);
            }
        }
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ArrayCopy)), span.line);
        regTop_ = savedTop;
        return dst;
    }

    if (cls == "Base64") {
        const uint8_t savedTop = regTop_;
        std::optional<HostFuncId> hid;
        if (fn == "encode") hid = HostFuncId::Base64Encode;
        else if (fn == "decode") hid = HostFuncId::Base64Decode;
        else if (fn == "encodeUrl") hid = HostFuncId::Base64UrlEncode;
        else if (fn == "decodeUrl") hid = HostFuncId::Base64UrlDecode;
        if (hid && args && args->size() == 1) {
            const uint8_t callBase = allocRegs(kStringSlots);
            const uint8_t rArg = compileExpr(*(*args)[0].value, callBase, sema::kStringType);
            if (rArg != callBase) emit(encodeABC(OpCode::StrClone, callBase, rArg), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(*hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Crypto") {
        const uint8_t savedTop = regTop_;
        if ((fn == "sha1" || fn == "sha1Base64" || fn == "sha256" || fn == "sha512") && args && args->size() == 1) {
            const HostFuncId hid = (fn == "sha1") ? HostFuncId::CryptoSha1
                                 : (fn == "sha1Base64") ? HostFuncId::CryptoSha1Base64
                                 : (fn == "sha256") ? HostFuncId::CryptoSha256
                                 : HostFuncId::CryptoSha512;
            const uint8_t callBase = allocRegs(kStringSlots);
            const uint8_t rArg = compileExpr(*(*args)[0].value, callBase, sema::kStringType);
            if (rArg != callBase) emit(encodeABC(OpCode::StrClone, callBase, rArg), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if ((fn == "hmacSha256" || fn == "constantTimeEquals" || fn == "bcryptVerify") && args && args->size() == 2) {
            const HostFuncId hid = (fn == "hmacSha256") ? HostFuncId::CryptoHmacSha256
                                 : (fn == "constantTimeEquals") ? HostFuncId::CryptoConstTimeEq
                                 : HostFuncId::CryptoBcryptVerify;
            const bool retStr = (fn == "hmacSha256");
            const uint8_t callBase = allocRegs(kStringSlots * 2);
            const uint8_t rA = compileExpr(*(*args)[0].value, callBase, sema::kStringType);
            if (rA != callBase) emit(encodeABC(OpCode::StrClone, callBase, rA), span.line);
            const uint8_t rB = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kStringType);
            if (rB != static_cast<uint8_t>(callBase + kStringSlots)) {
                emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + kStringSlots), rB), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) {
                if (retStr) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
                else emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            }
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "pbkdf2Sha256" && args && args->size() >= 2) {
            const uint8_t callBase = allocRegs(kStringSlots * 2 + 2);
            const uint8_t rPw = compileExpr(*(*args)[0].value, callBase, sema::kStringType);
            if (rPw != callBase) emit(encodeABC(OpCode::StrClone, callBase, rPw), span.line);
            const uint8_t rSalt = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kStringType);
            if (rSalt != static_cast<uint8_t>(callBase + kStringSlots)) {
                emit(encodeABC(OpCode::StrClone, static_cast<uint8_t>(callBase + kStringSlots), rSalt), span.line);
            }
            if (args->size() >= 3 && (*args)[2].value) {
                const uint8_t rIter = compileExpr(*(*args)[2].value, static_cast<uint8_t>(callBase + 2 * kStringSlots), sema::kIntType);
                if (rIter != static_cast<uint8_t>(callBase + 2 * kStringSlots)) {
                    emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2 * kStringSlots), rIter), span.line);
                }
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 2 * kStringSlots), 10000, span.line);
            }
            if (args->size() >= 4 && (*args)[3].value) {
                const uint8_t rDk = compileExpr(*(*args)[3].value, static_cast<uint8_t>(callBase + 2 * kStringSlots + 1), sema::kIntType);
                if (rDk != static_cast<uint8_t>(callBase + 2 * kStringSlots + 1)) {
                    emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 2 * kStringSlots + 1), rDk), span.line);
                }
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 2 * kStringSlots + 1), 32, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::CryptoPbkdf2Sha256)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "bcryptHash" && args && args->size() >= 1) {
            const uint8_t callBase = allocRegs(kStringSlots + 1);
            const uint8_t rPw = compileExpr(*(*args)[0].value, callBase, sema::kStringType);
            if (rPw != callBase) emit(encodeABC(OpCode::StrClone, callBase, rPw), span.line);
            if (args->size() >= 2 && (*args)[1].value) {
                const uint8_t rCost = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + kStringSlots), sema::kIntType);
                if (rCost != static_cast<uint8_t>(callBase + kStringSlots)) {
                    emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + kStringSlots), rCost), span.line);
                }
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + kStringSlots), 10, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::CryptoBcryptHash)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "randomHex") {
            const uint8_t callBase = allocRegs(kStringSlots);
            if (args && !args->empty() && (*args)[0].value) {
                const uint8_t rN = compileExpr(*(*args)[0].value, callBase, sema::kIntType);
                if (rN != callBase) emit(encodeABC(OpCode::Mov, callBase, rN), span.line);
            } else {
                emitIntConst(callBase, 16, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::CryptoRandomHex)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Platform") {
        const uint8_t savedTop = regTop_;
        if (fn == "env" && args && args->size() == 1) {
            const uint8_t callBase = allocRegs(kStringSlots);
            const uint8_t rName = compileExpr(*(*args)[0].value, callBase, sema::kStringType);
            if (rName != callBase) emit(encodeABC(OpCode::StrClone, callBase, rName), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::PlatformEnv)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        int64_t q = -1;
        if (fn == "osName") q = 0;
        else if (fn == "archName") q = 1;
        else if (fn == "triple") q = 2;
        else if (fn == "pointerSize") q = 3;
        else if (fn == "pathSeparator") q = 4;
        else if (fn == "lineSeparator") q = 5;
        if (q >= 0) {
            const uint8_t rw = (q == 3) ? 1 : kStringSlots;
            const uint8_t callBase = allocRegs(rw);
            emitIntConst(callBase, q, span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::PlatformQuery)), span.line);
            if (dst != callBase) {
                if (rw > 1) emit(encodeABC(OpCode::MovN, dst, callBase, rw), span.line);
                else emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            }
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Time") {
        const uint8_t savedTop = regTop_;
        if (fn == "nowMillis" || fn == "nowNanos") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(fn == "nowMillis" ? HostFuncId::TimeNowMillis : HostFuncId::TimeNowNanos)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "sleepMillis") {
            const uint8_t callBase = allocRegs(1);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, callBase, sema::kLongType);
                if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TimeSleepMillis)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "epochToParts") {
            const uint8_t callBase = allocRegs(2);
            if (args && args->size() >= 1) {
                const uint8_t r0 = compileExpr(*(*args)[0].value, callBase, sema::kLongType);
                if (r0 != callBase) emit(encodeABC(OpCode::Mov, callBase, r0), span.line);
            }
            if (args && args->size() >= 2) {
                const uint8_t r1 = compileExpr(*(*args)[1].value, static_cast<uint8_t>(callBase + 1), sema::kBoolType);
                if (r1 != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r1), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 1), 0, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TimeEpochToParts)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "partsToEpoch") {
            const uint8_t callBase = allocRegs(8);
            for (size_t i = 0; i < 8; ++i) {
                const sema::TypeID pt = (i == 7) ? sema::kBoolType : sema::kIntType;
                if (args && i < args->size()) {
                    const uint8_t r = compileExpr(*(*args)[i].value, static_cast<uint8_t>(callBase + i), pt);
                    if (r != static_cast<uint8_t>(callBase + i)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + i), r), span.line);
                } else {
                    emitIntConst(static_cast<uint8_t>(callBase + i), 0, span.line);
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TimePartsToEpoch)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "localOffsetSeconds") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TimeLocalOffsetSec)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Process") {
        const uint8_t savedTop = regTop_;
        auto packStrArg = [&](size_t idx, uint8_t slot) {
            if (args && idx < args->size()) {
                const uint8_t r = compileExpr(*(*args)[idx].value, slot, sema::kStringType);
                if (r != slot) emit(encodeABC(OpCode::StrClone, slot, r), span.line);
            } else {
                emit(encodeABx(OpCode::LoadKStr, slot, module_.constants.addString("")), span.line);
            }
        };
        if (fn == "rawExec") {
            const uint8_t callBase = allocRegs(kStringSlots);
            packStrArg(0, callBase);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessExec)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "rawRun") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(kStringSlots + 1));
            packStrArg(0, callBase);
            const uint8_t aReg = static_cast<uint8_t>(callBase + kStringSlots);
            if (args && args->size() >= 2) {
                const uint8_t r = compileExpr(*(*args)[1].value, aReg);
                if (r != aReg) emit(encodeABC(OpCode::Mov, aReg, r), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, aReg), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessRun)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "rawEnv") {
            const uint8_t callBase = allocRegs(kStringSlots);
            packStrArg(0, callBase);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessEnvGet)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "setEnv") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(kStringSlots * 2));
            packStrArg(0, callBase);
            packStrArg(1, static_cast<uint8_t>(callBase + kStringSlots));
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessEnvSet)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "cwd") {
            const uint8_t callBase = allocRegs(kStringSlots);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessCwd)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "setCwd") {
            const uint8_t callBase = allocRegs(kStringSlots);
            packStrArg(0, callBase);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessSetCwd)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "pid") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessPid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "exit") {
            const uint8_t callBase = allocRegs(1);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, callBase, sema::kIntType);
                if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
            } else {
                emitIntConst(callBase, 0, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ProcessExit)), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Regex") {
        const uint8_t savedTop = regTop_;
        auto packStrArg = [&](size_t idx, uint8_t slot) {
            if (args && idx < args->size()) {
                const uint8_t r = compileExpr(*(*args)[idx].value, slot, sema::kStringType);
                if (r != slot) emit(encodeABC(OpCode::StrClone, slot, r), span.line);
            } else {
                emit(encodeABx(OpCode::LoadKStr, slot, module_.constants.addString("")), span.line);
            }
        };
        if (fn == "isValid") {
            const uint8_t callBase = allocRegs(kStringSlots);
            packStrArg(0, callBase);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::RegexIsValid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "matches" || fn == "contains" || fn == "rawFind" || fn == "findAll" || fn == "split") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(kStringSlots * 2));
            packStrArg(0, callBase);
            packStrArg(1, static_cast<uint8_t>(callBase + kStringSlots));
            const HostFuncId hid = (fn == "matches") ? HostFuncId::RegexMatches
                                 : (fn == "contains") ? HostFuncId::RegexContains
                                 : (fn == "rawFind") ? HostFuncId::RegexFind
                                 : (fn == "findAll") ? HostFuncId::RegexFindAll
                                 : HostFuncId::RegexSplit;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "replace" || fn == "replaceFirst") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(kStringSlots * 3 + 1));
            packStrArg(0, callBase);
            packStrArg(1, static_cast<uint8_t>(callBase + kStringSlots));
            packStrArg(2, static_cast<uint8_t>(callBase + kStringSlots * 2));
            emitIntConst(static_cast<uint8_t>(callBase + kStringSlots * 3), fn == "replaceFirst" ? 1 : 0, span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::RegexReplace)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::MovN, dst, callBase, kStringSlots), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "KarFile") {
        const uint8_t savedTop = regTop_;
        auto packStrArg = [&](size_t idx, uint8_t slot) {
            if (args && idx < args->size()) {
                const uint8_t r = compileExpr(*(*args)[idx].value, slot, sema::kStringType);
                if (r != slot) emit(encodeABC(OpCode::StrClone, slot, r), span.line);
            } else {
                emit(encodeABx(OpCode::LoadKStr, slot, module_.constants.addString("")), span.line);
            }
        };
        if (fn == "rawNew") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::KarNew)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "rawOpen") {
            const uint8_t callBase = allocRegs(kStringSlots);
            packStrArg(0, callBase);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::KarOpen)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "rawAddText" || fn == "rawAddFile") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots * 2));
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, callBase, sema::kLongType);
                if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
            }
            packStrArg(1, static_cast<uint8_t>(callBase + 1));
            packStrArg(2, static_cast<uint8_t>(callBase + 1 + kStringSlots));
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(fn == "rawAddText" ? HostFuncId::KarAddText : HostFuncId::KarAddFile)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "rawHasEntry" || fn == "rawReadText" || fn == "rawRemoveEntry" || fn == "rawSave" || fn == "rawExtract") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(1 + kStringSlots));
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, callBase, sema::kLongType);
                if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
            }
            packStrArg(1, static_cast<uint8_t>(callBase + 1));
            const HostFuncId hid = (fn == "rawHasEntry") ? HostFuncId::KarHasEntry
                                 : (fn == "rawReadText") ? HostFuncId::KarReadText
                                 : (fn == "rawRemoveEntry") ? HostFuncId::KarRemoveEntry
                                 : (fn == "rawSave") ? HostFuncId::KarSave
                                 : HostFuncId::KarExtract;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "rawEntries" || fn == "rawClose") {
            const uint8_t callBase = allocRegs(1);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, callBase, sema::kLongType);
                if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(fn == "rawEntries" ? HostFuncId::KarEntries : HostFuncId::KarClose)), span.line);
            if (fn == "rawEntries" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Archive") {
        const uint8_t savedTop = regTop_;
        if (fn == "rawRun") {
            const uint8_t callBase = allocRegs(static_cast<uint8_t>(kStringSlots * 4));
            for (size_t i = 0; i < 4; ++i) {
                const uint8_t slot = static_cast<uint8_t>(callBase + i * kStringSlots);
                if (args && i < args->size()) {
                    const uint8_t r = compileExpr(*(*args)[i].value, slot, sema::kStringType);
                    if (r != slot) emit(encodeABC(OpCode::StrClone, slot, r), span.line);
                } else {
                    emit(encodeABx(OpCode::LoadKStr, slot, module_.constants.addString("")), span.line);
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ArchiveRun)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "PluginLoader") {
        const uint8_t savedTop = regTop_;
        if (fn == "rawLoadKar" || fn == "rawListKars") {
            const uint8_t callBase = allocRegs(kStringSlots);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, callBase, sema::kStringType);
                if (r != callBase) emit(encodeABC(OpCode::StrClone, callBase, r), span.line);
            } else {
                emit(encodeABx(OpCode::LoadKStr, callBase, module_.constants.addString("")), span.line);
            }
            const HostFuncId hid = (fn == "rawLoadKar") ? HostFuncId::PluginLoadKar : HostFuncId::PluginListKars;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "MutexLock") {
        const uint8_t savedTop = regTop_;
        if (fn == "acquire" || fn == "release" || fn == "tryAcquire") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            const HostFuncId hid = (fn == "acquire") ? HostFuncId::MutexAcquire
                                 : (fn == "release") ? HostFuncId::MutexRelease : HostFuncId::MutexTryAcquire;
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (fn == "tryAcquire" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "AtomicInt") {
        const uint8_t savedTop = regTop_;
        if (fn == "get") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::AtomicIntGet)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "set" || fn == "add" || fn == "sub") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 1), 1, span.line);
            }
            const HostFuncId hid = (fn == "set") ? HostFuncId::AtomicIntSet
                                 : ((fn == "add") ? HostFuncId::AtomicIntAdd : HostFuncId::AtomicIntSub);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(hid)), span.line);
            if (fn != "set" && dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "compareAndSet") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            for (size_t i = 0; i < 2; ++i) {
                if (args && i < args->size()) {
                    const uint8_t r = compileExpr(*(*args)[i].value, static_cast<uint8_t>(callBase + 1 + i), sema::kIntType);
                    if (r != static_cast<uint8_t>(callBase + 1 + i)) {
                        emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1 + i), r), span.line);
                    }
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::AtomicIntCas)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "AtomicBool") {
        const uint8_t savedTop = regTop_;
        if (fn == "get") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::AtomicBoolGet)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "set") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kBoolType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::AtomicBoolSet)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "compareAndSet") {
            const uint8_t callBase = allocRegs(3);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            for (size_t i = 0; i < 2; ++i) {
                if (args && i < args->size()) {
                    const uint8_t r = compileExpr(*(*args)[i].value, static_cast<uint8_t>(callBase + 1 + i), sema::kBoolType);
                    if (r != static_cast<uint8_t>(callBase + 1 + i)) {
                        emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1 + i), r), span.line);
                    }
                }
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::AtomicBoolCas)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Thread") {
        const uint8_t savedTop = regTop_;
        if (fn == "start" || fn == "listen") {
            const uint8_t callBase = allocRegs(2);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            const uint16_t runVslot = module_.getOrCreateVtableSlot("run^0#");
            emitIntConst(static_cast<uint8_t>(callBase + 1), static_cast<int64_t>(runVslot), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadStart)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "join") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadJoin)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "isRunning") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadIsRunning)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "yield") {
            const uint8_t callBase = allocRegs(1);
            emitIntConst(callBase, 0, span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadYield)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "sleep") {
            const uint8_t callBase = allocRegs(2);
            emitIntConst(callBase, 0, span.line);
            if (args && !args->empty()) {
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sema::kIntType);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
            } else {
                emitIntConst(static_cast<uint8_t>(callBase + 1), 0, span.line);
            }
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadSleep)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "spawnNoGc") {
            const uint8_t callBase = allocRegs(4);
            bool isInline = false;
            if (args && !args->empty()) {
                isInline = std::holds_alternative<frontend::LambdaExpr>((*args)[0].value->node);
                const uint8_t r = compileExpr(*(*args)[0].value, callBase, sig.params[0].type, isInline);
                if (r != callBase) emit(encodeABC(OpCode::Mov, callBase, r), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, callBase), span.line);
            }
            const uint16_t actionRunVslot = module_.getOrCreateVtableSlot("run^0#");
            emitIntConst(static_cast<uint8_t>(callBase + 1), static_cast<int64_t>(actionRunVslot), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 2), isInline ? 1 : 0, span.line);
            uint16_t threadClsIdx = 0xFFFFu;
            if (auto tTid = sema_->types.lookupByFqn("kinet.core.Thread")) {
                if (const ClassLayout* tLay = findLayout(*tTid)) threadClsIdx = tLay->classIdx;
            }
            emitIntConst(static_cast<uint8_t>(callBase + 3), static_cast<int64_t>(threadClsIdx), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadSpawnNoGc)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    if (cls == "Tasks" && fn == "scope") {
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(3);
        emitIntConst(callBase, 0, span.line);
        bool isInline = false;
        if (args && !args->empty()) {
            isInline = std::holds_alternative<frontend::LambdaExpr>((*args)[0].value->node);
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sig.params[0].type, isInline);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 1)), span.line);
        }
        std::string runKey = "run^0#";
        if (auto tsTid = sema_->types.lookupByFqn("kinet.core.TaskScope")) {
            runKey += std::to_string(*tsTid);
        }
        const uint16_t runVslot = module_.getOrCreateVtableSlot(runKey);
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(runVslot), span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TasksScopeRun)), span.line);
        if (isInline) {
            emit(encodeABC(OpCode::FreeObj, static_cast<uint8_t>(callBase + 1)), span.line);
        }
        regTop_ = savedTop;
        return dst;
    }

    if (cls == "TaskScope" && fn == "spawn") {
        const uint8_t savedTop = regTop_;
        const uint8_t callBase = allocRegs(4);
        emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
        bool isInline = false;
        if (args && !args->empty()) {
            isInline = std::holds_alternative<frontend::LambdaExpr>((*args)[0].value->node);
            const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sig.params[0].type, isInline);
            if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
        } else {
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 1)), span.line);
        }
        const uint16_t actionRunVslot = module_.getOrCreateVtableSlot("run^0#");
        emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(actionRunVslot), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 3), isInline ? 1 : 0, span.line);
        emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::TaskScopeSpawn)), span.line);
        regTop_ = savedTop;
        return dst;
    }

    if (cls == "ThreadPool") {
        const uint8_t savedTop = regTop_;
        if (fn == "submit") {
            const uint8_t callBase = allocRegs(4);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            bool isInline = false;
            if (args && !args->empty()) {
                isInline = std::holds_alternative<frontend::LambdaExpr>((*args)[0].value->node);
                const uint8_t r = compileExpr(*(*args)[0].value, static_cast<uint8_t>(callBase + 1), sig.params[0].type, isInline);
                if (r != static_cast<uint8_t>(callBase + 1)) emit(encodeABC(OpCode::Mov, static_cast<uint8_t>(callBase + 1), r), span.line);
            } else {
                emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(callBase + 1)), span.line);
            }
            const uint16_t actionRunVslot = module_.getOrCreateVtableSlot("run^0#");
            emitIntConst(static_cast<uint8_t>(callBase + 2), static_cast<int64_t>(actionRunVslot), span.line);
            emitIntConst(static_cast<uint8_t>(callBase + 3), isInline ? 1 : 0, span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadPoolSubmit)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "shutdown") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadPoolShutdown)), span.line);
            regTop_ = savedTop;
            return dst;
        }
        if (fn == "size") {
            const uint8_t callBase = allocRegs(1);
            emit(encodeABC(OpCode::Mov, callBase, receiverReg.value_or(0)), span.line);
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::ThreadPoolSize)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
            regTop_ = savedTop;
            return dst;
        }
    }

    return std::nullopt;
}

uint8_t Compiler::compileZeroArgCall(const sema::MethodSig& sig,
                                     std::optional<uint8_t> receiverReg,
                                     uint8_t dst,
                                     core::Span span,
                                     bool forceDirect,
                                     const frontend::Expr* callSite) {
    if (auto intr = tryCompileConcurrencyIntrinsic(sig, receiverReg, nullptr, dst, span)) {
        return *intr;
    }
    if (sig.isExtern) {
        std::vector<sema::TypeID> pTypes;
        pTypes.reserve(sig.params.size());
        for (const auto& p : sig.params) pTypes.push_back(p.type);
        const uint16_t extIdx = registerExternFunc(sig.name, sig.externLib, sig.returnType, pTypes);
        return compileExternCall(extIdx, sig.returnType, pTypes, nullptr, dst, span);
    }
    if (isHandleClass(sig.ownerClass)) {
        return compileHostCall(sig, receiverReg, nullptr, dst, span, false,
                               callSite ? exprType(*callSite) : sema::kErrorType);
    }
    if (sig.ownerClass == "Kinet" && sig.name == "gc") {
        emit(encodeABC(OpCode::GcCollect, 0), span.line);
        return dst;
    }
    if (sig.ownerClass == "Exception" && sig.name == "throw" && receiverReg) {
        emit(encodeABC(OpCode::Throw, *receiverReg), span.line);
        return dst;
    }
    if (sig.ownerClass == "Exception" && sig.name == "print" && receiverReg) {
        const uint8_t savedTop = regTop_;
        const uint8_t msgReg = allocRegs(kStringSlots);
        emit(encodeABC(OpCode::GetFieldStr, msgReg, *receiverReg, 0), span.line);
        emit(encodeABC(OpCode::PrintStr, msgReg), span.line);
        emit(encodeABC(OpCode::StrFree, msgReg), span.line);
        regTop_ = savedTop;
        return dst;
    }
    const bool useVirtual = !forceDirect && !sig.isClassManage &&
                            !(sig.decl && (sig.decl->isConstructor || sig.decl->isDestructor)) &&
                            !sig.overrideQualifier.has_value();
    auto fit = sigToFuncIdx_.find(&sig);
    if (!useVirtual && fit == sigToFuncIdx_.end()) {
        reportError("Method '" + std::string(sig.name) + "' has no compiled body", span);
        return dst;
    }

    const uint8_t savedTop = regTop_;
    const bool isExtMethod = (sig.extensionTargetTypeId != sema::kErrorType);
    const bool effectiveVirtual = useVirtual && !isExtMethod;
    const bool needsThis = !sig.isClassManage || isExtMethod;
    const uint8_t thisSlots = needsThis ? std::max<uint8_t>(1, slotWidth(isExtMethod ? sig.extensionTargetTypeId : sema::kAnyType)) : 0;
    const uint8_t retSlots = slotWidth(sig.returnType);
    uint8_t paramSlots = thisSlots;
    for (const auto& p : sig.params) {
        paramSlots = static_cast<uint8_t>(paramSlots + slotWidth(p.type));
    }
    const uint8_t asyncOffset = sig.isAsync ? 5u : 0u;
    const uint8_t callBase = allocRegs(std::max<uint8_t>(static_cast<uint8_t>(asyncOffset + paramSlots), std::max<uint8_t>(1, retSlots)));
    uint8_t cursor = static_cast<uint8_t>(callBase + asyncOffset);

    if (sig.isAsync) {
        const sema::TypeID innerRet = sema_->types.get(sig.returnType).inner;
        const uint16_t targetFnOrSlot = useVirtual ? module_.getOrCreateVtableSlot(vtableKey(sig)) : fit->second;
        emitIntConst(callBase, static_cast<int64_t>(targetFnOrSlot), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 1), useVirtual ? 1 : 0, span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 2), concurrencyElemKind(innerRet), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 3), slotWidth(innerRet), span.line);
        emitIntConst(static_cast<uint8_t>(callBase + 4), paramSlots, span.line);
    }

    if (needsThis) {
        if (receiverReg) {
            if (*receiverReg != cursor) {
                if (isExtMethod && sig.extensionTargetTypeId == sema::kStringType) {
                    emit(encodeABC(OpCode::StrClone, cursor, *receiverReg), span.line);
                } else {
                    emit(encodeABC(OpCode::MovN, cursor, *receiverReg, thisSlots), span.line);
                }
            }
        } else {
            emit(encodeABC(OpCode::LoadNull, cursor), span.line);
        }
        cursor = static_cast<uint8_t>(cursor + thisSlots);
    }
    for (size_t pi = 0; pi < sig.params.size(); ++pi) {
        const auto& p = sig.params[pi];
        const uint8_t w = slotWidth(p.type);
        if (p.isProvided) {
            const frontend::Expr* pExpr = nullptr;
            std::string_view pLocalName{};
            if (callSite) {
                if (auto pbit = sema_->providedBindings.find(callSite); pbit != sema_->providedBindings.end()) {
                    for (const auto& pb : pbit->second) {
                        if (pb.paramName == p.name) {
                            pExpr = pb.provideExpr;
                            pLocalName = pb.localName;
                            break;
                        }
                    }
                }
            }
            if (pExpr) {
                const uint8_t r = compileExpr(*pExpr, cursor, p.type, false);
                if (r != cursor) {
                    if (p.type == sema::kStringType) emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                    else emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
                }
            } else {
                const std::string_view lookupName = !pLocalName.empty() ? pLocalName : p.name;
                if (LocalVar* lv = findLocal(lookupName)) {
                    if (p.type == sema::kStringType) emit(encodeABC(OpCode::StrClone, cursor, lv->reg), span.line);
                    else emit(encodeABC(OpCode::MovN, cursor, lv->reg, w), span.line);
                }
            }
        } else {
            const frontend::Expr* defExpr = p.defaultValueExpr
                ? p.defaultValueExpr
                : (sig.decl && pi < sig.decl->params.size() ? sig.decl->params[pi].defaultValue.get() : nullptr);
            if (defExpr) {
                const uint8_t r = compileExpr(*defExpr, cursor, p.type, false);
                if (r != cursor) {
                    if (p.type == sema::kStringType) emit(encodeABC(OpCode::StrClone, cursor, r), span.line);
                    else emit(encodeABC(OpCode::MovN, cursor, r, w), span.line);
                }
            }
        }
        cursor = static_cast<uint8_t>(cursor + w);
    }

    if (sig.isAsync) {
        const frontend::Expr* execExpr = nullptr;
        for (const auto* mk : sig.appliedMarkAsts) {
            if (mk && mk->name == "async-thread" && !mk->args.empty() && mk->args[0].value) {
                execExpr = mk->args[0].value.get();
                break;
            }
        }
        if (execExpr) {
            const uint8_t execReg = compileExpr(*execExpr);
            const uint8_t totalArgs = static_cast<uint8_t>(5 + paramSlots);
            const uint8_t poolBase = allocRegs(static_cast<uint8_t>(1 + totalArgs));
            emit(encodeABC(OpCode::Mov, poolBase, execReg), span.line);
            emit(encodeABC(OpCode::MovN, static_cast<uint8_t>(poolBase + 1), callBase, totalArgs), span.line);
            emit(encodeABx(OpCode::HostCall, poolBase, static_cast<uint16_t>(HostFuncId::AsyncSpawnOnPool)), span.line);
            if (dst != poolBase) emit(encodeABC(OpCode::Mov, dst, poolBase), span.line);
        } else {
            emit(encodeABx(OpCode::HostCall, callBase, static_cast<uint16_t>(HostFuncId::AsyncSpawn)), span.line);
            if (dst != callBase) emit(encodeABC(OpCode::Mov, dst, callBase), span.line);
        }
        regTop_ = savedTop;
        return dst;
    }

    if (effectiveVirtual) {
        const uint16_t vslot = module_.getOrCreateVtableSlot(vtableKey(sig));
        emit(encodeABx(OpCode::CallVirtual, callBase, vslot), span.line);
    } else {
        emit(encodeABx(OpCode::Call, callBase, fit->second), span.line);
    }
    if (retSlots > 0 && dst != callBase) {
        emit(encodeABC(OpCode::MovN, dst, callBase, retSlots), span.line);
    }
    regTop_ = savedTop;
    return dst;
}

void Compiler::emitToString(uint8_t dstStr, uint8_t srcReg, sema::TypeID srcType, uint32_t line) {
    const sema::TypeID unwrapped = sema_->types.unwrapExact(srcType);
    const sema::TypeInfo& info = sema_->types.get(unwrapped);

    if (unwrapped == sema::kNullType) {
        emit(encodeABx(OpCode::LoadKStr, dstStr, module_.constants.addString("null")), line);
        return;
    }

    if (info.kind == sema::TypeKind::NonNull) {
        emitToString(dstStr, srcReg, info.inner, line);
        return;
    }

    if (info.kind == sema::TypeKind::Nullable) {
        const sema::TypeID innerT = info.inner;
        if (innerT == sema::kStringType || isHeapRefType(innerT)) {
            const size_t nullJmp = emitJump(OpCode::JmpIfFalse, srcReg, line);
            emitToString(dstStr, srcReg, innerT, line);
            const size_t endJmp = emitJump(OpCode::Jmp, 0, line);
            patchJump(nullJmp, chunk_->code.size());
            emit(encodeABx(OpCode::LoadKStr, dstStr, module_.constants.addString("null")), line);
            patchJump(endJmp, chunk_->code.size());
            return;
        }
        emitToString(dstStr, srcReg, innerT, line);
        return;
    }

    {
        const sema::TypeInfo& uInfo = sema_->types.get(unwrapped);
        if (uInfo.kind == sema::TypeKind::Intersection || uInfo.kind == sema::TypeKind::Self) {
            const size_t nullJmp = emitJump(OpCode::JmpIfFalse, srcReg, line);
            const uint8_t savedTop = regTop_;
            const uint8_t callBase = allocRegs(kStringSlots);
            emit(encodeABC(OpCode::Mov, callBase, srcReg), line);
            const uint16_t vslot = module_.getOrCreateVtableSlot("toString^0#");
            emit(encodeABx(OpCode::CallVirtual, callBase, vslot), line);
            emit(encodeABC(OpCode::StrClone, dstStr, callBase), line);
            emit(encodeABC(OpCode::StrFree, callBase), line);
            regTop_ = savedTop;
            const size_t endJmp = emitJump(OpCode::Jmp, 0, line);
            patchJump(nullJmp, chunk_->code.size());
            emit(encodeABx(OpCode::LoadKStr, dstStr, module_.constants.addString("null")), line);
            patchJump(endJmp, chunk_->code.size());
            return;
        }
    }

    if (const sema::ClassSymbol* cls = sema_->findClassByType(unwrapped)) {
        auto findToString = [&](auto&& self, const sema::ClassSymbol* c) -> const sema::MethodSig* {
            if (!c) return nullptr;
            for (const auto& m : c->methods) {
                if (!m.isClassManage && m.name == "toString" && m.params.empty() &&
                    m.returnType == sema::kStringType && !m.overrideQualifier.has_value()) {
                    return &m;
                }
            }
            for (const sema::TypeID b : c->bases) {
                if (const auto* found = self(self, sema_->findClassByType(b))) return found;
            }
            return nullptr;
        };
        const sema::MethodSig* toStringSig = findToString(findToString, cls);

        auto emitCallToString = [&]() {
            const uint8_t savedTop = regTop_;
            const uint8_t recvSlots = std::max<uint8_t>(1, slotWidth(unwrapped));
            const uint8_t callBase = allocRegs(std::max<uint8_t>(recvSlots, kStringSlots));
            emit(encodeABC(OpCode::MovN, callBase, srcReg, recvSlots), line);
            if (!cls->isFrame && !cls->isEnum) {
                const uint16_t vslot = module_.getOrCreateVtableSlot("toString^0#");
                emit(encodeABx(OpCode::CallVirtual, callBase, vslot), line);
            } else if (auto fit = sigToFuncIdx_.find(toStringSig); fit != sigToFuncIdx_.end()) {
                emit(encodeABx(OpCode::Call, callBase, fit->second), line);
            }
            emit(encodeABC(OpCode::StrClone, dstStr, callBase), line);
            emit(encodeABC(OpCode::StrFree, callBase), line);
            regTop_ = savedTop;
        };

        if (!cls->isFrame && !cls->isEnum) {
            const size_t nullJmp = emitJump(OpCode::JmpIfFalse, srcReg, line);
            emitCallToString();
            const size_t endJmp = emitJump(OpCode::Jmp, 0, line);
            patchJump(nullJmp, chunk_->code.size());
            emit(encodeABx(OpCode::LoadKStr, dstStr, module_.constants.addString("null")), line);
            patchJump(endJmp, chunk_->code.size());
            return;
        }
        if (toStringSig) {
            emitCallToString();
            return;
        }
    }

    if (unwrapped == sema::kStringType) {
        emit(encodeABC(OpCode::StrClone, dstStr, srcReg), line);
    } else if (sema_->types.isFloat(unwrapped)) {
        emit(encodeABC(OpCode::ToStrF64, dstStr, srcReg), line);
    } else if (unwrapped == sema::kBoolType) {
        emit(encodeABC(OpCode::ToStrBool, dstStr, srcReg), line);
    } else {
        emit(encodeABC(OpCode::ToStrI64, dstStr, srcReg), line);
    }
}

void Compiler::emit(uint32_t inst, uint32_t line) {
    chunk_->code.push_back(inst);
    chunk_->lines.push_back(line);
}

size_t Compiler::emitJump(OpCode op, uint8_t reg, uint32_t line) {
    const size_t pos = chunk_->code.size();
    emit(encodeAsBx(op, reg, 0), line);
    return pos;
}

void Compiler::patchJump(size_t pos, size_t target) {
    const int32_t rel = static_cast<int32_t>(target) - static_cast<int32_t>(pos + 1);
    if (rel < std::numeric_limits<int16_t>::min() || rel > std::numeric_limits<int16_t>::max()) {
        reportError("Jump target out of 16-bit offset range", core::Span{});
        return;
    }
    const uint32_t old = chunk_->code[pos];
    chunk_->code[pos] = encodeAsBx(decodeOp(old), decodeA(old), static_cast<int16_t>(rel));
}

void Compiler::emitIntConst(uint8_t dst, int64_t value, uint32_t line) {
    if (value >= std::numeric_limits<int16_t>::min() &&
        value <= std::numeric_limits<int16_t>::max()) {
        emit(encodeAsBx(OpCode::LoadI16, dst, static_cast<int16_t>(value)), line);
    } else {
        const uint16_t kIdx = module_.constants.addInt(value);
        emit(encodeABx(OpCode::LoadKI64, dst, kIdx), line);
    }
}

void Compiler::emitFloatConst(uint8_t dst, double value, uint32_t line) {
    const uint16_t kIdx = module_.constants.addFloat(value);
    emit(encodeABx(OpCode::LoadKF64, dst, kIdx), line);
}

uint16_t Compiler::allocGlobalSlots(sema::TypeID type) {
    const uint8_t w = std::max<uint8_t>(1, slotWidth(type));
    const uint16_t base = module_.globalSlots;
    module_.globalSlots = static_cast<uint16_t>(module_.globalSlots + w);
    const auto& info = sema_->types.get(type);
    if (isHeapRefType(type)) {
        module_.globalRefSlots.push_back(base);
    } else if (info.kind == sema::TypeKind::Exceptional) {
        if (isHeapRefType(info.inner)) module_.globalRefSlots.push_back(base);
        module_.globalRefSlots.push_back(static_cast<uint16_t>(base + w - 1));
    } else if (info.kind == sema::TypeKind::Tuple) {
        uint16_t off = 0;
        for (const sema::TypeID e : info.elements) {
            if (isHeapRefType(e)) module_.globalRefSlots.push_back(static_cast<uint16_t>(base + off));
            off = static_cast<uint16_t>(off + slotWidth(e));
        }
    }
    return base;
}

void Compiler::emitLoadGlobal(uint8_t dstReg, uint16_t globalSlot, uint8_t slots, uint32_t line) {
    const uint8_t n = std::max<uint8_t>(1, slots);
    for (uint8_t i = 0; i < n; ++i) {
        emit(encodeABx(OpCode::LoadGlobal, static_cast<uint8_t>(dstReg + i), static_cast<uint16_t>(globalSlot + i)), line);
    }
}

void Compiler::emitSetGlobal(uint8_t srcReg, uint16_t globalSlot, uint8_t slots, uint32_t line) {
    const uint8_t n = std::max<uint8_t>(1, slots);
    for (uint8_t i = 0; i < n; ++i) {
        emit(encodeABx(OpCode::SetGlobal, static_cast<uint8_t>(srcReg + i), static_cast<uint16_t>(globalSlot + i)), line);
    }
}

uint8_t Compiler::allocRegs(uint8_t count) {
    if (static_cast<uint16_t>(regTop_) + count > 255u) {
        reportError("Function exceeds 255 virtual register limit", core::Span{});
        const uint8_t base = regTop_;
        regTop_ = 255u;
        if (regTop_ > chunk_->maxRegs) chunk_->maxRegs = regTop_;
        return base;
    }
    const uint8_t base = regTop_;
    regTop_ = static_cast<uint8_t>(regTop_ + count);
    if (regTop_ > chunk_->maxRegs) chunk_->maxRegs = regTop_;
    return base;
}

void Compiler::emitDefersInScope(size_t scopeIdx, bool isReturn) {
    if (scopeIdx >= deferScopes_.size()) return;
    auto list = deferScopes_[scopeIdx];
    for (auto it = list.rbegin(); it != list.rend(); ++it) {
        const frontend::DeferStmt* df = *it;
        if (!df || !df->body) continue;
        if (df->kind == frontend::DeferKind::Exception) continue;
        if (df->kind == frontend::DeferKind::Return && !isReturn) continue;
        compileStmt(*df->body);
    }
}

void Compiler::pushScope() {
    scopes_.emplace_back();
    deferScopes_.emplace_back();
    narrowedUnionRegs_.emplace_back();
    scopeDeferBaseOrder_.push_back(currentActiveDeferOrder_);
}

void Compiler::emitLocalCleanup(const LocalVar& v, uint32_t line, bool isInnerScope) {
    if (v.isBoxedCell) return;
    const auto& info = sema_->types.get(v.type);
    if (v.type == sema::kStringType) {
        emit(encodeABC(OpCode::StrFree, v.reg), line);
    } else if (info.kind == sema::TypeKind::Exceptional) {
        const uint8_t exSlot = static_cast<uint8_t>(v.reg + v.slots - 1);
        emit(encodeABC(OpCode::FreeObj, exSlot), line);
        if (isInnerScope) emit(encodeABC(OpCode::LoadNull, exSlot), line);
        if (info.inner == sema::kStringType) {
            emit(encodeABC(OpCode::StrFree, v.reg), line);
        } else if (v.isOwnedHeap && isHeapRefType(info.inner)) {
            emitDestroyAndFree(v.reg, info.inner, line);
        } else if (isInnerScope && isHeapRefType(info.inner)) {
            emit(encodeABC(OpCode::LoadNull, v.reg), line);
        }
    } else if (info.kind == sema::TypeKind::Tuple) {
        uint8_t off = 0;
        for (const sema::TypeID e : info.elements) {
            if (e == sema::kStringType) emit(encodeABC(OpCode::StrFree, static_cast<uint8_t>(v.reg + off)), line);
            else if (isInnerScope && isHeapRefType(e)) emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(v.reg + off)), line);
            off = static_cast<uint8_t>(off + slotWidth(e));
        }
    } else if (info.kind == sema::TypeKind::Union) {
        if (std::find(info.elements.begin(), info.elements.end(), sema::kStringType) != info.elements.end()) {
            const uint8_t saved = regTop_;
            const uint8_t tagReg = allocRegs(1);
            const uint8_t cmpReg = allocRegs(1);
            emitIntConst(tagReg, static_cast<int64_t>(sema::kStringType), line);
            emit(encodeABC(OpCode::CmpEqI64, cmpReg, v.reg, tagReg), line);
            const size_t skip = emitJump(OpCode::JmpIfFalse, cmpReg, line);
            emit(encodeABC(OpCode::StrFree, static_cast<uint8_t>(v.reg + 1)), line);
            patchJump(skip, chunk_->code.size());
            regTop_ = saved;
        }
        if (isInnerScope) {
            emit(encodeABC(OpCode::LoadNull, v.reg), line);
            emit(encodeABC(OpCode::LoadNull, static_cast<uint8_t>(v.reg + 1)), line);
        }
    } else if (v.isOwnedHeap) {
        emitDestroyAndFree(v.reg, v.type, line);
    } else if (v.isOwnedConcurrency) {
        HostFuncId freeId = HostFuncId::ChannelFree;
        if (info.kind == sema::TypeKind::Shared)        freeId = HostFuncId::SharedFree;
        else if (info.kind == sema::TypeKind::Incoming) freeId = HostFuncId::IncomingFree;
        emit(encodeABx(OpCode::HostCall, v.reg, static_cast<uint16_t>(freeId)), line);
    } else if (isInnerScope && isHeapRefType(v.type)) {
        emit(encodeABC(OpCode::LoadNull, v.reg), line);
    }
}

void Compiler::popScope(uint32_t line) {
    if (scopes_.empty()) return;
    emitDefersInScope(scopes_.size() - 1, false);
    const bool isInnerScope = (scopes_.size() > 1);
    for (auto it = scopes_.back().rbegin(); it != scopes_.back().rend(); ++it) {
        emitLocalCleanup(*it, line, isInnerScope);
    }
    if (!scopes_.back().empty()) {
        uint8_t rewindTarget = scopes_.back().front().reg;
        if (chunk_) {
            for (const uint8_t r : chunk_->refRegSlots) {
                if (r >= rewindTarget && r + 1 > rewindTarget) rewindTarget = static_cast<uint8_t>(r + 1);
            }
            for (const auto& u : chunk_->unionRegSlots) {
                if (u.tagReg >= rewindTarget && u.tagReg + 2 > rewindTarget) rewindTarget = static_cast<uint8_t>(u.tagReg + 2);
            }
        }
        if (rewindTarget < regTop_) regTop_ = rewindTarget;
    }
    scopes_.pop_back();
    if (!deferScopes_.empty()) deferScopes_.pop_back();
    if (!narrowedUnionRegs_.empty()) narrowedUnionRegs_.pop_back();
    if (!scopeDeferBaseOrder_.empty()) {
        const uint32_t prevOrder = scopeDeferBaseOrder_.back();
        scopeDeferBaseOrder_.pop_back();
        if (prevOrder != currentActiveDeferOrder_) {
            currentActiveDeferOrder_ = prevOrder;
            if (deferCounterReg_) {
                emitIntConst(*deferCounterReg_, static_cast<int64_t>(prevOrder), line);
            }
        }
    }
}

void Compiler::emitScopeCleanupDownTo(size_t targetDepth, uint32_t line) {
    for (size_t d = scopes_.size(); d > targetDepth; --d) {
        emitDefersInScope(d - 1, targetDepth == 0);
        const auto& frame = scopes_[d - 1];
        const bool isInnerScope = (d > 1);
        for (auto it = frame.rbegin(); it != frame.rend(); ++it) {
            emitLocalCleanup(*it, line, isInnerScope);
        }
    }
}

void Compiler::emitActiveAftersDownTo(size_t targetDepth) {
    for (size_t i = activeAfters_.size(); i > targetDepth; --i) {
        const frontend::Stmt* afterStmt = activeAfters_[i - 1];
        const auto savedAfters = std::move(activeAfters_);
        activeAfters_.assign(savedAfters.begin(), savedAfters.begin() + static_cast<ptrdiff_t>(i - 1));
        compileStmt(*afterStmt);
        activeAfters_ = std::move(savedAfters);
    }
}

Compiler::LocalVar* Compiler::findLocal(std::string_view name) noexcept {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        for (auto& v : *it) {
            if (v.name == name) return &v;
        }
    }
    return nullptr;
}

Compiler::LocalVar& Compiler::declareLocal(std::string_view name, sema::TypeID type, bool isOwnedHeap, bool isManualHeap) {
    const uint8_t width = std::max<uint8_t>(1, slotWidth(type));
    const uint8_t reg = allocRegs(width);
    if (chunk_) {
        auto addRef = [&](uint8_t s) {
            if (std::find(chunk_->refRegSlots.begin(), chunk_->refRegSlots.end(), s) == chunk_->refRegSlots.end()) {
                chunk_->refRegSlots.push_back(s);
            }
        };
        const auto& info = sema_->types.get(type);
        if (isHeapRefType(type)) {
            addRef(reg);
        } else if (info.kind == sema::TypeKind::Exceptional) {
            if (isHeapRefType(info.inner)) addRef(reg);
            addRef(static_cast<uint8_t>(reg + width - 1));
        } else if (info.kind == sema::TypeKind::Tuple) {
            uint8_t off = 0;
            for (const sema::TypeID e : info.elements) {
                if (isHeapRefType(e)) addRef(static_cast<uint8_t>(reg + off));
                off = static_cast<uint8_t>(off + slotWidth(e));
            }
        } else if (info.kind == sema::TypeKind::Union) {
            std::vector<uint32_t> refTags;
            for (const sema::TypeID e : info.elements) {
                if (isHeapRefType(e)) refTags.push_back(e);
            }
            if (!refTags.empty()) {
                chunk_->unionRegSlots.push_back(UnionRefSlot{.tagReg = reg, .refTags = std::move(refTags)});
            }
        }
    }
    scopes_.back().push_back(LocalVar{
        .name = name,
        .type = type,
        .reg = reg,
        .slots = width,
        .isOwnedHeap = isOwnedHeap,
        .isManualHeap = isManualHeap
    });
    return scopes_.back().back();
}

const sema::MethodSig* Compiler::resolveZeroArgMethod(sema::TypeID receiverType,
                                                      std::string_view name,
                                                      std::optional<std::string_view> unifier,
                                                      sema::TypeID expectedRet) const noexcept {
    const sema::ClassSymbol* cls = sema_->findClassByType(receiverType);
    if (!cls) return nullptr;

    const sema::MethodSig* fallback = nullptr;
    for (const auto& m : cls->methods) {
        if (m.name != name) continue;
        if (unifier && m.unifier != *unifier) continue;
        if (!m.params.empty()) continue;
        if (m.returnType == expectedRet) return &m;
        if (!fallback) fallback = &m;
    }
    return fallback;
}

std::optional<int64_t> Compiler::tryEvalConstInt(const frontend::Expr& expr) const noexcept {
    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node)) {
        if (lit->kind == frontend::TokenKind::IntLiteral) return parseIntLexeme(lit->value);
        return std::nullopt;
    }
    if (const auto* grp = std::get_if<frontend::GroupingExpr>(&expr.node)) {
        return tryEvalConstInt(*grp->inner);
    }
    if (const auto* un = std::get_if<frontend::UnaryExpr>(&expr.node)) {
        if (!un->isPostfix && un->op == frontend::TokenKind::Minus) {
            if (auto v = tryEvalConstInt(*un->operand)) {
                if (*v == std::numeric_limits<int64_t>::min()) return std::nullopt;
                return -(*v);
            }
        }
        return std::nullopt;
    }
    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&expr.node)) {
        const auto l = tryEvalConstInt(*bin->left);
        const auto r = tryEvalConstInt(*bin->right);
        if (!l || !r) return std::nullopt;
        const uint64_t ul = static_cast<uint64_t>(*l);
        const uint64_t ur = static_cast<uint64_t>(*r);
        switch (bin->op) {
            case frontend::TokenKind::Plus:    return static_cast<int64_t>(ul + ur);
            case frontend::TokenKind::Minus:   return static_cast<int64_t>(ul - ur);
            case frontend::TokenKind::Star:    return static_cast<int64_t>(ul * ur);
            case frontend::TokenKind::Slash:
                return (*r != 0 && !(*l == std::numeric_limits<int64_t>::min() && *r == -1))
                    ? std::optional<int64_t>(*l / *r) : std::nullopt;
            case frontend::TokenKind::Percent:
                return (*r != 0 && !(*l == std::numeric_limits<int64_t>::min() && *r == -1))
                    ? std::optional<int64_t>(*l % *r) : std::nullopt;
            case frontend::TokenKind::Amp:     return (*l) & (*r);
            case frontend::TokenKind::Pipe:    return (*l) | (*r);
            case frontend::TokenKind::Shl:     return (*r >= 0 && *r < 64) ? std::optional<int64_t>(static_cast<int64_t>(ul << *r)) : std::nullopt;
            case frontend::TokenKind::Shr:     return (*r >= 0 && *r < 64) ? std::optional<int64_t>(*l >> *r) : std::nullopt;
            case frontend::TokenKind::Power: {
                if (*r < 0 || *r > 62) return std::nullopt;
                uint64_t res = 1, b = ul;
                int64_t e = *r;
                while (e > 0) {
                    if ((e & 1) != 0) res *= b;
                    b *= b;
                    e >>= 1;
                }
                return static_cast<int64_t>(res);
            }
            default: return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<double> Compiler::tryEvalConstDouble(const frontend::Expr& expr) const noexcept {
    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node)) {
        if (lit->kind == frontend::TokenKind::FloatLiteral) return parseFloatLexeme(lit->value);
        if (lit->kind == frontend::TokenKind::IntLiteral) return static_cast<double>(parseIntLexeme(lit->value));
        return std::nullopt;
    }
    if (const auto* grp = std::get_if<frontend::GroupingExpr>(&expr.node)) return tryEvalConstDouble(*grp->inner);
    if (const auto* un = std::get_if<frontend::UnaryExpr>(&expr.node);
        un && !un->isPostfix && un->op == frontend::TokenKind::Minus) {
        if (auto v = tryEvalConstDouble(*un->operand)) return -(*v);
        return std::nullopt;
    }
    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&expr.node)) {
        const auto l = tryEvalConstDouble(*bin->left);
        const auto r = tryEvalConstDouble(*bin->right);
        if (!l || !r) return std::nullopt;
        switch (bin->op) {
            case frontend::TokenKind::Plus:  return *l + *r;
            case frontend::TokenKind::Minus: return *l - *r;
            case frontend::TokenKind::Star:  return *l * *r;
            case frontend::TokenKind::Slash: return (*r != 0.0) ? std::optional<double>(*l / *r) : std::nullopt;
            default: return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<bool> Compiler::tryEvalConstBool(const frontend::Expr& expr) const noexcept {
    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node)) {
        if (lit->kind == frontend::TokenKind::KwTrue) return true;
        if (lit->kind == frontend::TokenKind::KwFalse) return false;
        return std::nullopt;
    }
    if (const auto* grp = std::get_if<frontend::GroupingExpr>(&expr.node)) return tryEvalConstBool(*grp->inner);
    if (const auto* un = std::get_if<frontend::UnaryExpr>(&expr.node);
        un && !un->isPostfix && un->op == frontend::TokenKind::Bang) {
        if (auto v = tryEvalConstBool(*un->operand)) return !(*v);
        return std::nullopt;
    }
    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&expr.node)) {
        if (bin->op == frontend::TokenKind::AndAnd || bin->op == frontend::TokenKind::OrOr) {
            const auto l = tryEvalConstBool(*bin->left);
            const auto r = tryEvalConstBool(*bin->right);
            if (l && r) return (bin->op == frontend::TokenKind::AndAnd) ? (*l && *r) : (*l || *r);
            return std::nullopt;
        }
        const auto li = tryEvalConstInt(*bin->left);
        const auto ri = tryEvalConstInt(*bin->right);
        if (li && ri) {
            switch (bin->op) {
                case frontend::TokenKind::EqEq:      return *li == *ri;
                case frontend::TokenKind::BangEq:    return *li != *ri;
                case frontend::TokenKind::Less:      return *li < *ri;
                case frontend::TokenKind::LessEq:    return *li <= *ri;
                case frontend::TokenKind::Greater:   return *li > *ri;
                case frontend::TokenKind::GreaterEq: return *li >= *ri;
                default: break;
            }
        }
    }
    return std::nullopt;
}

size_t Compiler::estimateStaticArenaBytes(const frontend::Stmt& stmt) const noexcept {
    size_t total = 0;
    auto scan = [&](auto&& self, const frontend::Stmt& st) -> void {
        if (const auto* blk = std::get_if<frontend::BlockStmt>(&st.node)) {
            for (const auto& s : blk->statements) self(self, *s);
        } else if (const auto* vd = std::get_if<frontend::VarDeclStmt>(&st.node)) {
            if (vd->initializer) {
                const sema::TypeID t = exprType(*vd->initializer);
                if (const ClassLayout* lay = findLayout(t)) {
                    total += 32u + static_cast<size_t>(lay->totalSlots) * 8u;
                }
            }
        }
    };
    scan(scan, stmt);
    return total;
}

void Compiler::reportError(std::string message, core::Span span) {
    errors_.push_back(CompileError{.message = std::move(message), .span = span});
}

}